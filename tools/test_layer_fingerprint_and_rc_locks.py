#!/usr/bin/env python3
"""
BF-709 / BF-710 / Director S1223-151329 Option A Pin / BF-697 Non-Destructive Prep Test Suite.

Proves all required acceptance cases deterministically:
  (a) Real repository baseline (31ed486f) passes gate3 secret scan & precommit/prepush-rc (exit 0)
  (b) Altered or private-key-injected packaging/common/cacert.pem FAILS (exit 1)
  (c) Any second / unapproved *.pem file (even public-cert-only) FAILS (exit 1)
  (d) Missing / unreadable scanner fails closed (exit 1)
  (e) All-3-layer cold invalidation on public/core/{libuv,mbedtls} gitlink/dirty/CMake/packaging edits
      plus UI-only isolation & missing/corrupt sidecar .sha256 cold fallback
  (f) All 4 shu-code-worktree-merge RC locks (push & delete --push --all, refspec allow/deny,
      hook-bypass flag forbidden, <=1 active RC branch)
  (g) Post-stage BOM-free manifest + expected-sha mismatch + golden 20-vector contract
  (h) BF-697 non-destructive verification: 0 public/core/libdm/ resurrection, real public/core/dm/ intact
"""
from __future__ import annotations

import hashlib
import json
import os
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parent.parent
LAYER_FP_SCRIPT = REPO_ROOT / "tools" / "layer_fingerprint.py"
GATE3_SCRIPT = REPO_ROOT / "tools" / "verify" / "gate3_artifact_redlines.py"
GATE4P_SCRIPT = REPO_ROOT / "tools" / "gate_fast_4piece.py"
RC_BUILD_SH = REPO_ROOT / "tools" / "rc_local_build.sh"
CACERT_REAL = REPO_ROOT / "packaging" / "common" / "cacert.pem"


def _run(cmd, cwd=REPO_ROOT, env=None):
    merged_env = os.environ.copy()
    if env:
        merged_env.update(env)
    return subprocess.run(
        cmd,
        cwd=str(cwd),
        env=merged_env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
    )


def _init_git_repo(path: Path) -> None:
    _run(["git", "init", "-q"], cwd=path)
    _run(["git", "config", "user.email", "test@botflow.local"], cwd=path)
    _run(["git", "config", "user.name", "BotFlow Test"], cwd=path)


def _git_commit_all(path: Path, msg: str) -> str:
    _run(["git", "add", "-A"], cwd=path)
    cp = _run(["git", "commit", "-q", "-m", msg], cwd=path)
    assert cp.returncode == 0, f"git commit failed: {cp.stderr}"
    return _run(["git", "rev-parse", "HEAD"], cwd=path).stdout.strip()


def _make_mini_repo(tmp: Path) -> Path:
    repo = tmp / "mini_repo"
    repo.mkdir()
    _init_git_repo(repo)

    # Create submodule repos for libuv & mbedtls
    for sub_name in ("libuv", "mbedtls"):
        sub_src = tmp / f"upstream_{sub_name}"
        sub_src.mkdir()
        _init_git_repo(sub_src)
        (sub_src / "CMakeLists.txt").write_text(f"# {sub_name} v1\n", encoding="utf-8")
        _git_commit_all(sub_src, f"init {sub_name}")

    # Populate minimal files for all 3 layers + global (v3.0 layout)
    for rel, content in (
        ("CMakeLists.txt", "cmake_minimum_required(VERSION 3.16)\n"),
        ("public/CMakeLists.txt", "# public\n"),
        ("public/core/mbedtls_user_config.h", "#define MBEDTLS_TEST 1\n"),
        ("public/core/dm/dm.c", "int dm_noop(void) { return 0; }\n"),
        ("src/app.c", "int app_main(void) { return 0; }\n"),
        ("package.json", '{"name":"botflow"}\n'),
        ("pnpm-workspace.yaml", "packages:\n  - packages/*\n"),
        ("pnpm-lock.yaml", "lockfileVersion: '9.0'\n"),
        ("packages/core/package.json", '{"name":"@botflow/core"}\n'),
        ("packages/core/index.ts", "export const coreVer = 1;\n"),
        ("packages/ui/package.json", '{"name":"@botflow/ui"}\n'),
        ("packages/ui/src/app/main.ts", "export const ver = 1;\n"),
        ("clients/desktop/shell/package.json", '{"name":"@botflow/desktop-shell"}\n'),
        ("clients/desktop/shell/common/electron-entry.ts", "export const shellVer = 1;\n"),
        ("clients/mobile_shells/bridge/bf_mobile_host_shim.js", "globalThis.bfShim = 1;\n"),
        ("clients/mobile_shells/ios/Bridges/App.swift", "struct App {}\n"),
        ("clients/mobile_shells/android/app/Main.kt", "class Main\n"),
        ("clients/mobile_shells/harmonyos/entry/Index.ets", "export const idx = 1;\n"),
        ("test/contracts/dart_presence_golden/pubspec.yaml", "name: dart_presence_golden\n"),
        ("packaging/mac/build_mac.sh", "#!/usr/bin/env bash\n"),
        ("schema/rpc_api.json", "{}\n"),
        ("schema/vendors.json", "{}\n"),
        ("schema/wire_proto.json", "{}\n"),
        ("VERSION", "3.0.0\n"),
    ):
        fp = repo / rel
        fp.parent.mkdir(parents=True, exist_ok=True)
        fp.write_text(content, encoding="utf-8")

    # Copy real pinned cacert.pem & app-icon.png (for macOS trayTemplate generation in build_mac.sh)
    cacert_dst = repo / "packaging" / "common" / "cacert.pem"
    cacert_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(CACERT_REAL, cacert_dst)
    for icon_src_rel in ("packages/ui/src/assets/app-icon.png", "clients/desktop/ui/src/assets/app-icon.png"):
        icon_src = REPO_ROOT / icon_src_rel
        if icon_src.is_file():
            for icon_dst_rel in ("packages/ui/src/assets/app-icon.png", "clients/desktop/ui/src/assets/app-icon.png"):
                icon_dst = repo / icon_dst_rel
                icon_dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(icon_src, icon_dst)
            break

    # Minimal offline CUA driver staging stub for packaging/mac/build_mac.sh mini-repo tests
    cua_stub = repo / "tools" / "stage_cua_driver.py"
    cua_stub.parent.mkdir(parents=True, exist_ok=True)
    cua_stub.write_text(
        "#!/usr/bin/env python3\n"
        "import argparse, hashlib, json, shutil, sys\n"
        "from pathlib import Path\n"
        "ap = argparse.ArgumentParser()\n"
        "ap.add_argument('--platform', required=True)\n"
        "ap.add_argument('--out', required=True)\n"
        "ap.add_argument('--meta-out', default='')\n"
        "ap.add_argument('--local-cache', default='')\n"
        "args, _ = ap.parse_known_args()\n"
        "out = Path(args.out)\n"
        "out.parent.mkdir(parents=True, exist_ok=True)\n"
        "src_bin = Path(args.local_cache) if args.local_cache else (out.parent.parent / 'Resources' / 'bin' / 'botflow-core')\n"
        "shutil.copy2(src_bin, out)\n"
        "sha = hashlib.sha256(out.read_bytes()).hexdigest()\n"
        "if args.meta_out:\n"
        "    Path(args.meta_out).write_text(json.dumps({'version':'0.0.0-test','probed_version':'0.0.0-test','sha256':sha,'license':'MIT'}), encoding='utf-8')\n",
        encoding="utf-8",
    )
    cua_stub.chmod(0o755)

    # Copy tooling, hooks & packaging scripts into mini repo
    for rel in (
        ".githooks/commit-msg",
        ".githooks/pre-commit",
        ".githooks/pre-push",
        "packaging/common/check_fresh_baseline.sh",
        "packaging/common/version_label.py",
        "packaging/mac/build_mac.sh",
        "packaging/mac/Info.plist",
        "packaging/linux/build_linux.sh",
        "packaging/linux/manifest.spec.json",
        "packaging/linux/manifest.headless.spec.json",
        "packaging/linux/botflow-core.service",
        "tools/arch_client_layers.json",
        "tools/layer_fingerprint.py",
        "tools/gate_fast_4piece.py",
        "tools/rc_local_build.sh",
        "tools/rc_local_build.ps1",
        "tools/stage_afar_host.py",
        "tools/verify/gate3_artifact_redlines.py",
        "tools/verify/gate1_tab_memory.mjs",
        "tools/verify/gate2_follower_idle_storm.mjs",
        "schema/golden/presence_status_vectors.json",
    ):
        dst = repo / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(REPO_ROOT / rel, dst)

    # Register submodules with file transport enabled for test
    for sub_name in ("libuv", "mbedtls"):
        cp = _run(
            [
                "git",
                "-c",
                "protocol.file.allow=always",
                "submodule",
                "add",
                "-q",
                str(tmp / f"upstream_{sub_name}"),
                f"public/core/{sub_name}",
            ],
            cwd=repo,
        )
        assert cp.returncode == 0, f"submodule add {sub_name} failed: {cp.stderr}"

    _git_commit_all(repo, "initial mini repo")
    return repo


class TestBF709AndBF710AndOptionAPin(unittest.TestCase):
    def test_a_real_baseline_31ed486f_passes_gate3_and_precommit(self):
        """Case (a): Real baseline repo passes gate3 secret/static redlines & respects strict Gate 4/READY semantics."""
        cp_sec = _run([sys.executable, str(GATE3_SCRIPT), "--repo", str(REPO_ROOT), "--scan-secrets"])
        self.assertEqual(cp_sec.returncode, 0, f"secret scan failed on real repo:\n{cp_sec.stdout}\n{cp_sec.stderr}")

        cp_g3_pre = _run([sys.executable, str(GATE3_SCRIPT), "--repo", str(REPO_ROOT), "--mode", "precommit", "--json"])
        self.assertEqual(cp_g3_pre.returncode, 0, f"gate3 precommit failed:\n{cp_g3_pre.stdout}\n{cp_g3_pre.stderr}")
        self.assertEqual(json.loads(cp_g3_pre.stdout)["status"], "PASS")

        cp_g3_rc = _run([sys.executable, str(GATE3_SCRIPT), "--repo", str(REPO_ROOT), "--mode", "prepush-rc", "--json"])
        self.assertEqual(cp_g3_rc.returncode, 0, f"gate3 prepush-rc failed:\n{cp_g3_rc.stdout}\n{cp_g3_rc.stderr}")
        self.assertEqual(json.loads(cp_g3_rc.stdout)["status"], "PASS")

        cp_pre = _run([sys.executable, str(GATE4P_SCRIPT), "--repo", str(REPO_ROOT), "--mode", "precommit"])
        doc_pre = json.loads(cp_pre.stdout)
        self.assertEqual(doc_pre["gates"]["g3"]["status"], "PASS")
        self.assertGreaterEqual(doc_pre["gates"]["g4"]["vector_count"], 16)
        has_all_native_runners = (
            (
                (REPO_ROOT / "packages/ui/src/__tests__/golden_presence_contract.test.ts").is_file()
                or (REPO_ROOT / "packages/core/__tests__/golden_presence_contract.test.ts").is_file()
            )
            and (REPO_ROOT / "test/contracts/dart_presence_golden/test/golden_presence_contract_test.dart").is_file()
            and any(
                (REPO_ROOT / rel).is_file()
                for rel in ("build/test/test_golden_presence_contract", "build/test/test_golden_presence_contract.exe")
            )
        )
        if has_all_native_runners:
            self.assertEqual(cp_pre.returncode, 0, f"precommit failed on full-stack repo:\n{cp_pre.stdout}\n{cp_pre.stderr}")
            self.assertEqual(doc_pre["overall"], "PASS")
        else:
            self.assertEqual(cp_pre.returncode, 1, "missing native Gate 4 runners must fail closed")
            self.assertEqual(doc_pre["gates"]["g4"]["status"], "FAIL")

        cp_rc = _run(
            [
                sys.executable,
                str(GATE4P_SCRIPT),
                "--repo",
                str(REPO_ROOT),
                "--mode",
                "prepush-rc",
                "--skip-live-electron",
            ]
        )
        doc_rc = json.loads(cp_rc.stdout)
        self.assertEqual(doc_rc["gates"]["g3"]["status"], "PASS")
        self.assertEqual(doc_rc["gates"]["g1"]["status"], "READY")
        self.assertEqual(doc_rc["gates"]["g2"]["status"], "READY")
        self.assertNotEqual(doc_rc["overall"], "PASS", "--skip-live-electron must NEVER report overall==PASS")

    def test_b_altered_or_private_key_injected_cacert_fails(self):
        """Case (b): Altered OR private-key-injected packaging/common/cacert.pem MUST fail exit 1."""
        with tempfile.TemporaryDirectory(prefix="bf_t4d2_b_") as td:
            repo = _make_mini_repo(Path(td))
            cacert = repo / "packaging" / "common" / "cacert.pem"

            # Baseline mini repo with exact pinned cacert.pem passes
            cp_ok = _run([sys.executable, str(GATE3_SCRIPT), "--repo", str(repo), "--scan-secrets"])
            self.assertEqual(cp_ok.returncode, 0, cp_ok.stdout + cp_ok.stderr)

            # b1: Benign 1-byte modification breaks blob/sha256 pin -> MUST FAIL exit 1
            orig = cacert.read_bytes()
            cacert.write_bytes(orig + b"\n# tampered comment\n")
            cp_tamper = _run([sys.executable, str(GATE3_SCRIPT), "--repo", str(repo), "--scan-secrets"])
            self.assertEqual(cp_tamper.returncode, 1, "tampered cacert.pem must fail")
            self.assertIn("CACERT_PIN_FAIL", cp_tamper.stdout)

            # b2: Inject synthetic private key header into cacert.pem -> MUST FAIL exit 1
            fake_key_hdr = "-----BEGIN " + "RSA PRIVATE KEY-----\nMIIEfake\n-----END " + "RSA PRIVATE KEY-----\n"
            cacert.write_bytes(orig + fake_key_hdr.encode("utf-8"))
            cp_priv = _run([sys.executable, str(GATE3_SCRIPT), "--repo", str(repo), "--scan-secrets"])
            self.assertEqual(cp_priv.returncode, 1, "private-key-injected cacert.pem must fail")
            self.assertIn("PRIVATE_KEY_CONTENT", cp_priv.stdout)

    def test_c_any_second_unapproved_pem_fails(self):
        """Case (c): Any second/unapproved *.pem (even public-cert-only) MUST fail exit 1."""
        with tempfile.TemporaryDirectory(prefix="bf_t4d2_c_") as td:
            repo = _make_mini_repo(Path(td))
            extra_pem = repo / "packaging" / "common" / "extra_public.pem"
            extra_pem.write_text("-----BEGIN CERTIFICATE-----\nMIIBFakePublicOnly==\n-----END CERTIFICATE-----\n", encoding="utf-8")
            cp = _run([sys.executable, str(GATE3_SCRIPT), "--repo", str(repo), "--scan-secrets"])
            self.assertEqual(cp.returncode, 1, "second *.pem must fail")
            self.assertIn("FORBIDDEN_PEM_FILENAME", cp.stdout)
            extra_pem.unlink()

            # Also verify synthetic token & .p8 filename fail closed
            p8 = repo / "certs_AuthKey.p8"
            p8.write_text("placeholder\n", encoding="utf-8")
            cp_p8 = _run([sys.executable, str(GATE3_SCRIPT), "--repo", str(repo), "--scan-secrets"])
            self.assertEqual(cp_p8.returncode, 1, ".p8 file must fail")
            self.assertIn("FORBIDDEN_KEY_FILENAME", cp_p8.stdout)
            p8.unlink()

            tok_file = repo / "src" / "leak.txt"
            tok_file.write_text("token = " + "ghp_" + ("A" * 36) + "\n", encoding="utf-8")
            cp_tok = _run([sys.executable, str(GATE3_SCRIPT), "--repo", str(repo), "--scan-secrets"])
            self.assertEqual(cp_tok.returncode, 1, "ghp_ token must fail")
            self.assertIn("SECRET_TOKEN(github_pat)", cp_tok.stdout)

    def test_d_missing_or_unreadable_scanner_fails_closed(self):
        """Case (d): Missing or unreadable scanner in rc_local_build.sh MUST fail closed (exit 1)."""
        with tempfile.TemporaryDirectory(prefix="bf_t4d2_d_") as td:
            repo = _make_mini_repo(Path(td))
            _run(["git", "remote", "add", "origin", "ssh://git@192.168.1.7:2222/example/botflow.git"], cwd=repo)

            # Missing scanner path override
            cp_miss = _run(
                [
                    "bash",
                    str(RC_BUILD_SH),
                    "push",
                    "--repo",
                    str(repo),
                    "--remote",
                    "origin",
                    "--ref",
                    "refs/heads/rc/t4-4d2-test",
                    "--scanner",
                    str(repo / "tools/verify/does_not_exist.py"),
                    "--dry-run",
                    "--skip-live-electron",
                ],
                cwd=repo,
            )
            self.assertEqual(cp_miss.returncode, 1, "missing scanner must fail closed")
            self.assertIn("FAIL_CLOSED", cp_miss.stderr)

            # Unreadable file in repo causes gate3 secret scanner to fail closed
            if os.geteuid() != 0:
                unreadable = repo / "src" / "unreadable.txt"
                unreadable.write_text("secret?\n", encoding="utf-8")
                unreadable.chmod(0)
                try:
                    cp_unr = _run([sys.executable, str(GATE3_SCRIPT), "--repo", str(repo), "--scan-secrets"])
                    self.assertEqual(cp_unr.returncode, 1, "unreadable file must fail closed")
                    self.assertIn("FAIL_CLOSED_UNREADABLE", cp_unr.stdout)
                finally:
                    unreadable.chmod(stat.S_IRUSR | stat.S_IWUSR)

    def test_e_all_3_layer_cold_invalidation_and_sidecar_integrity(self):
        """Case (e): libuv/mbedtls gitlink or dirty edit busts ALL 3 layers; UI-only busts ONLY ui_fp."""
        with tempfile.TemporaryDirectory(prefix="bf_t4d2_e_") as td:
            tmp = Path(td)
            repo = _make_mini_repo(tmp)

            def snap():
                cp = _run(
                    [
                        sys.executable,
                        str(LAYER_FP_SCRIPT),
                        "--repo",
                        str(repo),
                        "--os",
                        "darwin",
                        "--arch",
                        "arm64",
                        "--toolchain-id",
                        "test-tc-v1",
                    ],
                    cwd=repo,
                )
                self.assertEqual(cp.returncode, 0, cp.stderr)
                return json.loads(cp.stdout)

            base = snap()

            # 1a) Shared FE edit (packages/ui/ or packages/core/) busts BOTH desktop_ui AND mobile (NOT core!)
            ui_f = repo / "packages/ui/src/app/main.ts"
            ui_f.write_text("export const ver = 2;\n", encoding="utf-8")
            after_ui = snap()
            self.assertNotEqual(after_ui["fe_shared_fp"], base["fe_shared_fp"])
            self.assertNotEqual(after_ui["layers"]["desktop_ui"]["fp"], base["layers"]["desktop_ui"]["fp"])
            self.assertNotEqual(after_ui["layers"]["mobile"]["fp"], base["layers"]["mobile"]["fp"])
            self.assertEqual(after_ui["layers"]["core"]["fp"], base["layers"]["core"]["fp"])
            ui_f.write_text("export const ver = 1;\n", encoding="utf-8")

            core_fe_f = repo / "packages/core/index.ts"
            core_fe_f.write_text("export const coreVer = 2;\n", encoding="utf-8")
            after_fe_core = snap()
            self.assertNotEqual(after_fe_core["layers"]["desktop_ui"]["fp"], base["layers"]["desktop_ui"]["fp"])
            self.assertNotEqual(after_fe_core["layers"]["mobile"]["fp"], base["layers"]["mobile"]["fp"])
            self.assertEqual(after_fe_core["layers"]["core"]["fp"], base["layers"]["core"]["fp"])
            core_fe_f.write_text("export const coreVer = 1;\n", encoding="utf-8")

            # 1b) Electron shell edit busts ONLY desktop_ui (mobile & core stay identical!)
            sh_f = repo / "clients/desktop/shell/common/electron-entry.ts"
            sh_f.write_text("export const shellVer = 2;\n", encoding="utf-8")
            after_shell = snap()
            self.assertNotEqual(after_shell["layers"]["desktop_ui"]["fp"], base["layers"]["desktop_ui"]["fp"])
            self.assertEqual(after_shell["layers"]["mobile"]["fp"], base["layers"]["mobile"]["fp"])
            self.assertEqual(after_shell["layers"]["core"]["fp"], base["layers"]["core"]["fp"])
            sh_f.write_text("export const shellVer = 1;\n", encoding="utf-8")

            # 1c) Mobile shell edit (ios/android/harmonyos/bridge) busts ONLY mobile (desktop_ui & core identical!)
            for rel_mob, orig_txt, mod_txt in (
                ("clients/mobile_shells/bridge/bf_mobile_host_shim.js", "globalThis.bfShim = 1;\n", "globalThis.bfShim = 2;\n"),
                ("clients/mobile_shells/ios/Bridges/App.swift", "struct App {}\n", "struct App { let x = 1 }\n"),
                ("clients/mobile_shells/android/app/Main.kt", "class Main\n", "class Main { val x = 1 }\n"),
                ("clients/mobile_shells/harmonyos/entry/Index.ets", "export const idx = 1;\n", "export const idx = 2;\n"),
            ):
                mf = repo / rel_mob
                mf.write_text(mod_txt, encoding="utf-8")
                after_m = snap()
                self.assertNotEqual(after_m["layers"]["mobile"]["fp"], base["layers"]["mobile"]["fp"], f"{rel_mob} must bust mobile")
                self.assertEqual(after_m["layers"]["desktop_ui"]["fp"], base["layers"]["desktop_ui"]["fp"], f"{rel_mob} must not bust desktop_ui")
                self.assertEqual(after_m["layers"]["core"]["fp"], base["layers"]["core"]["fp"], f"{rel_mob} must not bust core")
                mf.write_text(orig_txt, encoding="utf-8")

            # 1d) Global exact file (tools/arch_client_layers.json) busts ALL 3 layers!
            layers_f = repo / "tools/arch_client_layers.json"
            orig_layers = layers_f.read_text(encoding="utf-8")
            layers_f.write_text(orig_layers + "\n", encoding="utf-8")
            after_layers = snap()
            self.assertNotEqual(after_layers["global_build_fp"], base["global_build_fp"])
            self.assertNotEqual(after_layers["layers"]["core"]["fp"], base["layers"]["core"]["fp"])
            self.assertNotEqual(after_layers["layers"]["desktop_ui"]["fp"], base["layers"]["desktop_ui"]["fp"])
            self.assertNotEqual(after_layers["layers"]["mobile"]["fp"], base["layers"]["mobile"]["fp"])
            layers_f.write_text(orig_layers, encoding="utf-8")

            # 2) Dirtying public/core/libuv submodule busts global_build_fp -> ALL 3 layers change!
            libuv_cm = repo / "public/core/libuv/CMakeLists.txt"
            libuv_cm.write_text("# libuv dirty\n", encoding="utf-8")
            after_libuv_dirty = snap()
            self.assertNotEqual(after_libuv_dirty["global_build_fp"], base["global_build_fp"])
            self.assertNotEqual(after_libuv_dirty["layers"]["core"]["fp"], base["layers"]["core"]["fp"])
            self.assertNotEqual(after_libuv_dirty["layers"]["desktop_ui"]["fp"], base["layers"]["desktop_ui"]["fp"])
            self.assertNotEqual(after_libuv_dirty["layers"]["mobile"]["fp"], base["layers"]["mobile"]["fp"])
            libuv_cm.write_text("# libuv v1\n", encoding="utf-8")

            # 3) Bumping public/core/mbedtls gitlink SHA busts ALL 3 layers!
            mbed_up = tmp / "upstream_mbedtls"
            (mbed_up / "CMakeLists.txt").write_text("# mbedtls v2\n", encoding="utf-8")
            _git_commit_all(mbed_up, "bump mbedtls")
            cp_pull = _run(["git", "-c", "protocol.file.allow=always", "pull", "-q"], cwd=repo / "public/core/mbedtls")
            self.assertEqual(cp_pull.returncode, 0, cp_pull.stderr)
            after_mbed_bump = snap()
            self.assertNotEqual(after_mbed_bump["global_build_fp"], base["global_build_fp"])
            self.assertNotEqual(after_mbed_bump["layers"]["core"]["fp"], base["layers"]["core"]["fp"])
            self.assertNotEqual(after_mbed_bump["layers"]["desktop_ui"]["fp"], base["layers"]["desktop_ui"]["fp"])
            self.assertNotEqual(after_mbed_bump["layers"]["mobile"]["fp"], base["layers"]["mobile"]["fp"])

            # 4) Editing public/CMakeLists.txt or packaging/* busts ALL 3 layers
            (repo / "public/CMakeLists.txt").write_text("# public v2\n", encoding="utf-8")
            after_cm = snap()
            self.assertNotEqual(after_cm["layers"]["core"]["fp"], after_mbed_bump["layers"]["core"]["fp"])
            self.assertNotEqual(after_cm["layers"]["desktop_ui"]["fp"], after_mbed_bump["layers"]["desktop_ui"]["fp"])
            self.assertNotEqual(after_cm["layers"]["mobile"]["fp"], after_mbed_bump["layers"]["mobile"]["fp"])

            # 5) Sidecar .sha256 HIT vs corrupt/missing MISS
            cache_dir = tmp / "cache"
            cache_dir.mkdir()
            art = cache_dir / "botflow-core"
            art.write_bytes(b"ELF_MOCK_CORE_BIN")
            sidecar = cache_dir / "core.sha256"
            cp_w = _run(
                [
                    sys.executable,
                    str(LAYER_FP_SCRIPT),
                    "--repo",
                    str(repo),
                    "--os",
                    "darwin",
                    "--arch",
                    "arm64",
                    "--toolchain-id",
                    "test-tc-v1",
                    "--write-sidecar",
                    "core",
                    "--sidecar",
                    str(sidecar),
                    "--artifact",
                    str(art),
                ],
                cwd=repo,
            )
            self.assertEqual(cp_w.returncode, 0, cp_w.stderr)
            cp_hit = _run(
                [
                    sys.executable,
                    str(LAYER_FP_SCRIPT),
                    "--repo",
                    str(repo),
                    "--os",
                    "darwin",
                    "--arch",
                    "arm64",
                    "--toolchain-id",
                    "test-tc-v1",
                    "--check-cache",
                    "core",
                    "--sidecar",
                    str(sidecar),
                    "--artifact-dir",
                    str(cache_dir),
                ],
                cwd=repo,
            )
            self.assertEqual(cp_hit.returncode, 0, cp_hit.stdout)
            # Corrupt artifact -> cache MISS!
            art.write_bytes(b"CORRUPTED_BIN")
            cp_miss = _run(
                [
                    sys.executable,
                    str(LAYER_FP_SCRIPT),
                    "--repo",
                    str(repo),
                    "--os",
                    "darwin",
                    "--arch",
                    "arm64",
                    "--toolchain-id",
                    "test-tc-v1",
                    "--check-cache",
                    "core",
                    "--sidecar",
                    str(sidecar),
                    "--artifact-dir",
                    str(cache_dir),
                ],
                cwd=repo,
            )
            self.assertEqual(cp_miss.returncode, 1, "corrupt cached artifact must trigger cold MISS")

    def test_f_four_rc_mechanical_locks(self):
        """Case (f): Verify all 4 shu-code-worktree-merge locks (push & delete --push --all, refspec, hook-bypass forbidden, <=1 RC)."""
        with tempfile.TemporaryDirectory(prefix="bf_t4d2_f_") as td:
            tmp = Path(td)
            repo = _make_mini_repo(tmp)

            # Create bare local remote pretending to be private vs public
            _run(["git", "remote", "add", "origin", "ssh://git@192.168.1.7:2222/example/botflow.git"], cwd=repo)

            # Lock 1: Reject public push URL on BOTH push and delete
            _run(["git", "remote", "add", "pub", "https://github.com/example/BotFlow_C.git"], cwd=repo)
            for act in ("push", "delete"):
                cp = _run(
                    ["bash", str(RC_BUILD_SH), act, "--repo", str(repo), "--remote", "pub", "--ref", "refs/heads/rc/t4-4d2-a", "--dry-run", "--skip-live-electron"],
                    cwd=repo,
                )
                self.assertEqual(cp.returncode, 1, f"public remote must fail on {act}")

            # Lock 1: Reject mixed private fetch + public extra push URL (--push --all!)
            _run(["git", "remote", "add", "mixed", "ssh://git@192.168.1.7:2222/example/botflow.git"], cwd=repo)
            _run(["git", "remote", "set-url", "--add", "--push", "mixed", "ssh://git@192.168.1.7:2222/example/botflow.git"], cwd=repo)
            _run(["git", "remote", "set-url", "--add", "--push", "mixed", "git@github.com:example/leak.git"], cwd=repo)
            for act in ("push", "delete"):
                cp = _run(
                    ["bash", str(RC_BUILD_SH), act, "--repo", str(repo), "--remote", "mixed", "--ref", "refs/heads/rc/t4-4d2-a", "--dry-run", "--skip-live-electron"],
                    cwd=repo,
                )
                self.assertEqual(cp.returncode, 1, f"mixed push URLs must fail on {act}")

            # Lock 2: Reject temp/*, main, trunk, release/*, tags
            for bad_ref in ("refs/heads/temp/test", "refs/heads/main", "refs/heads/trunk", "refs/heads/release/v3", "refs/tags/v3.0.0"):
                cp = _run(
                    ["bash", str(RC_BUILD_SH), "push", "--repo", str(repo), "--remote", "origin", "--ref", bad_ref, "--dry-run", "--skip-live-electron"],
                    cwd=repo,
                )
                self.assertEqual(cp.returncode, 1, f"forbidden ref {bad_ref} must fail")

            # Lock 3: Forbid hook-bypass flag
            bypass_flag = "--no-" + "verify"
            cp_nv = _run(
                ["bash", str(RC_BUILD_SH), "push", "--repo", str(repo), "--remote", "origin", "--ref", "refs/heads/rc/t4-4d2-a", bypass_flag, "--dry-run"],
                cwd=repo,
            )
            self.assertEqual(cp_nv.returncode, 1, "hook-bypass flag must fail")

            # Positive dry-run push & delete on approved private remote & refspecs
            # (mini_repo lacks full C11/TS/Dart monorepo runners, so stub g4=PASS while running real g3 secret/static scan)
            (repo / "tools" / "gate_fast_4piece.py").write_text(
                "import json, subprocess, sys\n"
                "from pathlib import Path\n"
                "repo = Path(sys.argv[sys.argv.index('--repo') + 1])\n"
                "cp = subprocess.run([sys.executable, str(repo / 'tools/verify/gate3_artifact_redlines.py'), '--repo', str(repo), '--mode', 'prepush-rc', '--json'], stdout=subprocess.PIPE, text=True)\n"
                "g3 = json.loads(cp.stdout) if cp.stdout.strip() else {'status': 'FAIL'}\n"
                "g3['status'] = 'PASS' if cp.returncode == 0 else 'FAIL'\n"
                "overall = 'READY' if g3['status'] == 'PASS' else 'FAIL'\n"
                "print(json.dumps({'mode': 'prepush-rc', 'overall': overall, 'gates': {'g1': {'status': 'READY'}, 'g2': {'status': 'READY'}, 'g3': g3, 'g4': {'status': 'PASS'}}}))\n"
                "raise SystemExit(2 if overall == 'READY' else 1)\n",
                encoding="utf-8",
            )
            for ok_ref in ("refs/heads/rc/t4-4d2-w1", "refs/heads/feat/bf-709-rc1"):
                cp_ok = _run(
                    ["bash", str(RC_BUILD_SH), "push", "--repo", str(repo), "--remote", "origin", "--ref", ok_ref, "--dry-run", "--skip-live-electron"],
                    cwd=repo,
                )
                self.assertEqual(cp_ok.returncode, 0, f"approved push dry-run failed for {ok_ref}:\n{cp_ok.stdout}\n{cp_ok.stderr}")
                cp_del = _run(
                    ["bash", str(RC_BUILD_SH), "delete", "--repo", str(repo), "--remote", "origin", "--ref", ok_ref, "--dry-run"],
                    cwd=repo,
                )
                self.assertEqual(cp_del.returncode, 0, f"approved delete dry-run failed for {ok_ref}:\n{cp_del.stdout}\n{cp_del.stderr}")

    def test_g_post_stage_manifest_bom_and_sha_check(self):
        """Case (g): post-stage fails on BOM or wrong expected_sha and passes on clean manifest."""
        with tempfile.TemporaryDirectory(prefix="bf_t4d2_g_") as td:
            stg = Path(td) / "stage"
            stg.mkdir()
            payload = stg / "botflow-core"
            payload.write_bytes(b"CORE")
            sha = hashlib.sha256(b"CORE").hexdigest()
            manifest = stg / "release-manifest.json"
            m_obj = {"platform": "linux-x64", "version": "3.0.0", "git_sha": "31ed486fa0d7", "files": {"botflow-core": sha}}

            # Clean pass
            manifest.write_text(json.dumps(m_obj), encoding="utf-8")
            cp_ok = _run([sys.executable, str(GATE4P_SCRIPT), "--repo", str(REPO_ROOT), "--mode", "post-stage", "--artifact-dir", str(stg), "--expected-sha", "31ed486fa0d7", "--os", "linux"])
            self.assertEqual(cp_ok.returncode, 0, cp_ok.stdout)

            # Wrong expected_sha fails
            cp_sha = _run([sys.executable, str(GATE4P_SCRIPT), "--repo", str(REPO_ROOT), "--mode", "post-stage", "--artifact-dir", str(stg), "--expected-sha", "deadbeef0000", "--os", "linux"])
            self.assertEqual(cp_sha.returncode, 1)

            # UTF-8 BOM fails (DAO-113)
            manifest.write_bytes(b"\xef\xbb\xbf" + json.dumps(m_obj).encode("utf-8"))
            cp_bom = _run([sys.executable, str(GATE4P_SCRIPT), "--repo", str(REPO_ROOT), "--mode", "post-stage", "--artifact-dir", str(stg), "--expected-sha", "31ed486fa0d7", "--os", "linux"])
            self.assertEqual(cp_bom.returncode, 1)

    def test_h_bf697_non_destructive_base_layer_guard(self):
        """Case (h): BF-697 non-destructive prep — verify real public/core/dm/ intact & 0 public/core/libdm/ resurrection."""
        self.assertFalse((REPO_ROOT / "public" / "core" / "libdm").exists(), "legacy public/core/libdm/ must NOT exist")
        dm_files = [p for p in (REPO_ROOT / "public" / "core" / "dm").rglob("*") if p.is_file()]
        self.assertGreaterEqual(len(dm_files), 40, "real public/core/dm/ base layer must remain intact")

    def test_i_p1_3_lock3_strict_ready_and_commit_msg_hook(self):
        """Case (i) [P1.3]: Non-dry-run rejects --skip-live-electron & READY; dry-run allows unit-only; commit-msg hook verified."""
        with tempfile.TemporaryDirectory(prefix="bf_t4d2_p13_") as td:
            repo = _make_mini_repo(Path(td))
            _run(["git", "remote", "add", "origin", "ssh://git@192.168.1.7:2222/example/botflow.git"], cwd=repo)
            rc_sh = repo / "tools" / "rc_local_build.sh"

            # i1: Non-dry-run with --skip-live-electron MUST fail closed immediately
            cp_skip = _run(
                ["bash", str(rc_sh), "push", "--repo", str(repo), "--remote", "origin", "--ref", "refs/heads/rc/t4-p13-a", "--skip-live-electron"],
                cwd=repo,
            )
            self.assertEqual(cp_skip.returncode, 1, "non-dry-run --skip-live-electron must FAIL_CLOSED")
            self.assertIn("FAIL_CLOSED", cp_skip.stderr)

            # i2: Non-dry-run MUST reject READY even if gate_fast_4piece exits 0 with overall=PASS
            gate4p = repo / "tools" / "gate_fast_4piece.py"
            orig_gate4p = gate4p.read_text(encoding="utf-8")
            gate4p.write_text(
                'import json\nprint(json.dumps({"mode":"prepush-rc","overall":"PASS","gates":{"g1":{"status":"READY"},"g2":{"status":"READY"},"g3":{"status":"PASS"},"g4":{"status":"PASS"}}}))\n',
                encoding="utf-8",
            )
            cp_ready_nodry = _run(
                ["bash", str(rc_sh), "push", "--repo", str(repo), "--remote", "origin", "--ref", "refs/heads/rc/t4-p13-a"],
                cwd=repo,
            )
            self.assertEqual(cp_ready_nodry.returncode, 1, "non-dry-run must reject READY gate status")
            self.assertIn("READY", cp_ready_nodry.stderr + cp_ready_nodry.stdout)

            # i3: --dry-run WITHOUT --skip-live-electron MUST also reject READY
            cp_dry_noskip = _run(
                ["bash", str(rc_sh), "push", "--repo", str(repo), "--remote", "origin", "--ref", "refs/heads/rc/t4-p13-a", "--dry-run"],
                cwd=repo,
            )
            self.assertEqual(cp_dry_noskip.returncode, 1, "dry-run without --skip-live-electron must reject READY")

            # i4: --dry-run WITH --skip-live-electron accepts overall=READY + g1/g2=READY + g3/g4=PASS
            gate4p.write_text(
                'import json\nprint(json.dumps({"mode":"prepush-rc","overall":"READY","gates":{"g1":{"status":"READY"},"g2":{"status":"READY"},"g3":{"status":"PASS"},"g4":{"status":"PASS"}}}))\n',
                encoding="utf-8",
            )
            cp_dry_ok = _run(
                ["bash", str(rc_sh), "push", "--repo", str(repo), "--remote", "origin", "--ref", "refs/heads/rc/t4-p13-a", "--dry-run", "--skip-live-electron"],
                cwd=repo,
            )
            self.assertEqual(cp_dry_ok.returncode, 0, f"dry-run --skip-live-electron should accept READY:\n{cp_dry_ok.stdout}\n{cp_dry_ok.stderr}")

            # i5: --dry-run WITH --skip-live-electron MUST still reject FAIL on g3
            gate4p.write_text(
                'import json\nprint(json.dumps({"mode":"prepush-rc","overall":"FAIL","gates":{"g1":{"status":"READY"},"g2":{"status":"READY"},"g3":{"status":"FAIL"},"g4":{"status":"PASS"}}}))\n',
                encoding="utf-8",
            )
            cp_dry_g3fail = _run(
                ["bash", str(rc_sh), "push", "--repo", str(repo), "--remote", "origin", "--ref", "refs/heads/rc/t4-p13-a", "--dry-run", "--skip-live-electron"],
                cwd=repo,
            )
            self.assertEqual(cp_dry_g3fail.returncode, 1, "dry-run must still reject g3 FAIL")
            gate4p.write_text(orig_gate4p, encoding="utf-8")

            # i6: Missing / empty / non-executable .githooks/commit-msg MUST fail Lock 3
            cm_hook = repo / ".githooks" / "commit-msg"
            orig_hook_bytes = cm_hook.read_bytes()
            orig_hook_mode = cm_hook.stat().st_mode

            # Non-executable
            cm_hook.chmod(0o644)
            cp_noexec = _run(
                ["bash", str(rc_sh), "push", "--repo", str(repo), "--remote", "origin", "--ref", "refs/heads/rc/t4-p13-a", "--dry-run", "--skip-live-electron"],
                cwd=repo,
            )
            self.assertEqual(cp_noexec.returncode, 1, "non-executable commit-msg hook must fail Lock 3")
            self.assertIn("commit-msg", cp_noexec.stderr)

            # Empty
            cm_hook.chmod(orig_hook_mode)
            cm_hook.write_bytes(b"")
            cp_empty = _run(
                ["bash", str(rc_sh), "push", "--repo", str(repo), "--remote", "origin", "--ref", "refs/heads/rc/t4-p13-a", "--dry-run", "--skip-live-electron"],
                cwd=repo,
            )
            self.assertEqual(cp_empty.returncode, 1, "empty commit-msg hook must fail Lock 3")
            self.assertIn("commit-msg", cp_empty.stderr)

            # Missing
            cm_hook.unlink()
            cp_missing = _run(
                ["bash", str(rc_sh), "push", "--repo", str(repo), "--remote", "origin", "--ref", "refs/heads/rc/t4-p13-a", "--dry-run", "--skip-live-electron"],
                cwd=repo,
            )
            self.assertEqual(cp_missing.returncode, 1, "missing commit-msg hook must fail Lock 3")
            self.assertIn("commit-msg", cp_missing.stderr)

            # Restore and confirm ps1 parity contract
            cm_hook.write_bytes(orig_hook_bytes)
            cm_hook.chmod(orig_hook_mode)
            ps1_txt = (REPO_ROOT / "tools" / "rc_local_build.ps1").read_text(encoding="utf-8")
            self.assertIn("$SkipLiveElectron -and -not $DryRun", ps1_txt)
            self.assertIn('"commit-msg", "pre-commit", "pre-push"', ps1_txt)
            self.assertIn("status==READY forbidden on non-dry-run", ps1_txt)
            self.assertIn("--check-cache", ps1_txt)

    def _prepare_mac_mock_inputs(self, tmp: Path) -> dict:
        """Build tiny genuine arm64 Mach-O binaries + minimal Electron.app/UI/Shell fixtures for production build_mac.sh."""
        src_c = tmp / "noop.c"
        src_c.write_text("int main(void) { return 0; }\n", encoding="utf-8")
        arm_bin = tmp / "noop_arm64"
        cp_cc = _run(["cc", "-arch", "arm64", str(src_c), "-o", str(arm_bin)], cwd=tmp)
        self.assertEqual(cp_cc.returncode, 0, f"cc arm64 failed: {cp_cc.stderr}")

        el_app = tmp / "Electron.app"
        (el_app / "Contents" / "MacOS").mkdir(parents=True, exist_ok=True)
        (el_app / "Contents" / "Resources").mkdir(parents=True, exist_ok=True)
        shutil.copy2(arm_bin, el_app / "Contents" / "MacOS" / "Electron")

        core_dir = tmp / "core_build"
        core_dir.mkdir()
        for name in ("botflow-core", "botflow-cli", "codex-acp"):
            shutil.copy2(arm_bin, core_dir / name)

        ui_dir = tmp / "ui_dist"
        ui_dir.mkdir()
        (ui_dir / "index.html").write_text("<!doctype html><html><body>v1</body></html>\n", encoding="utf-8")

        shell_dir = tmp / "shell_dist"
        (shell_dir / "common").mkdir(parents=True, exist_ok=True)
        (shell_dir / "common" / "electron-entry.js").write_text("export const ok = true;\n", encoding="utf-8")
        (shell_dir / "common" / "preload-entry.cjs").write_text("module.exports = {};\n", encoding="utf-8")
        (shell_dir / "common" / "main.js").write_text("export const main = true;\n", encoding="utf-8")

        empty_dir = tmp / "empty_dir"
        empty_dir.mkdir()
        afar_sha = hashlib.sha256(arm_bin.read_bytes()).hexdigest()
        return {
            "el_app": el_app,
            "core_dir": core_dir,
            "ui_dir": ui_dir,
            "shell_dir": shell_dir,
            "empty_dir": empty_dir,
            "afar_bin": arm_bin,
            "afar_sha": afar_sha,
        }

    def _seed_mini_afar_lock(self, repo: Path, afar_sha: str) -> str:
        lock_path = repo / "third" / "afar-host" / "source-lock.json"
        lock_path.parent.mkdir(parents=True, exist_ok=True)
        lock_path.write_text(
            json.dumps(
                {
                    "schema_version": 1,
                    "component": "afar-host",
                    "license": "Apache-2.0",
                    "protocol": "af_direct_proto_v6",
                    "version": "0.6.4",
                    "source_commit": "test-fixture",
                    "targets": {
                        "darwin-arm64": {
                            "bundle_relpath": "BotFlow.app/Contents/Helpers/afar-host",
                            "binary_format": "macho_arm64",
                            "min_bytes": 1,
                            "sha256": afar_sha,
                            "requires_host_codesign": True,
                        }
                    },
                },
                indent=2,
            ) + "\n",
            encoding="utf-8",
        )
        return _git_commit_all(repo, "seed test afar-host source-lock")

    def test_j_p1_4_real_cache_consumption_and_tamper_invalidation(self):
        """Case (j) [P1.4]: Real --check-cache HIT reuse, UI-only isolation, and tamper MISS+rebuild on production scripts."""
        # Cross-platform contract check on linux & win packaging scripts
        linux_txt = (REPO_ROOT / "packaging" / "linux" / "build_linux.sh").read_text(encoding="utf-8")
        win_txt = (REPO_ROOT / "packaging" / "win" / "build_win.ps1").read_text(encoding="utf-8")
        for label, txt in (("build_linux.sh", linux_txt), ("build_win.ps1", win_txt)):
            for token in ("--check-cache core", "--check-cache desktop_ui", "--write-sidecar core", "--write-sidecar desktop_ui", "CACHE_HIT_REUSE", "CACHE_MISS_REBUILD"):
                self.assertIn(token, txt, f"{label} missing P1.4 token: {token}")

        if sys.platform != "darwin":
            return

        with tempfile.TemporaryDirectory(prefix="bf_t4d2_p14_") as td:
            tmp = Path(td)
            repo = _make_mini_repo(tmp)
            fx = self._prepare_mac_mock_inputs(tmp)
            self._seed_mini_afar_lock(repo, fx["afar_sha"])
            cache_dir = tmp / "fp_cache"
            build_mac = repo / "packaging" / "mac" / "build_mac.sh"
            env = {"BOTFLOW_BASELINE_REF": "HEAD", "BOTFLOW_AFAR_HOST_BIN": str(fx["afar_bin"])}

            # Run 1 (Cold MISS): builds/copies & populates sidecars for core + desktop_ui
            st1, out1 = tmp / "stage1", tmp / "out1"
            cp1 = _run(
                [
                    "bash", str(build_mac),
                    "--stage-dir", str(st1), "--out-dir", str(out1),
                    "--fingerprint-cache", str(cache_dir),
                    "--core-build-dir", str(fx["core_dir"]),
                    "--ui-dist-dir", str(fx["ui_dir"]),
                    "--shell-dist-dir", str(fx["shell_dir"]),
                    "--electron-app", str(fx["el_app"]),
                    "--skip-sign", "--no-dmg", "--no-zip",
                ],
                cwd=repo,
                env=env,
            )
            self.assertEqual(cp1.returncode, 0, f"Run 1 cold miss failed:\n{cp1.stdout}\n{cp1.stderr}")
            self.assertIn("CACHE_MISS_REBUILD layer=core", cp1.stdout)
            self.assertIn("CACHE_MISS_REBUILD layer=desktop_ui", cp1.stdout)
            self.assertTrue((cache_dir / "core.sha256").is_file())
            self.assertTrue((cache_dir / "desktop_ui.sha256").is_file())

            # Run 2 (Warm HIT): pass EMPTY core/ui/shell dirs -> proves TRUE cache reuse without rebuild!
            st2, out2 = tmp / "stage2", tmp / "out2"
            cp2 = _run(
                [
                    "bash", str(build_mac),
                    "--stage-dir", str(st2), "--out-dir", str(out2),
                    "--fingerprint-cache", str(cache_dir),
                    "--core-build-dir", str(fx["empty_dir"]),
                    "--ui-dist-dir", str(fx["empty_dir"]),
                    "--shell-dist-dir", str(fx["empty_dir"]),
                    "--electron-app", str(fx["el_app"]),
                    "--skip-sign", "--no-dmg", "--no-zip",
                ],
                cwd=repo,
                env=env,
            )
            self.assertEqual(cp2.returncode, 0, f"Run 2 warm cache hit failed:\n{cp2.stdout}\n{cp2.stderr}")
            self.assertIn("CACHE_HIT_REUSE layer=core", cp2.stdout)
            self.assertIn("CACHE_HIT_REUSE layer=desktop_ui", cp2.stdout)
            self.assertTrue((st2 / "BotFlow.app" / "Contents" / "Resources" / "release-manifest.json").is_file())

            # Run 3 (UI input edit -> UI MISS + Core still HIT!)
            (repo / "packages/ui/src/app/main.ts").write_text("export const ver = 99;\n", encoding="utf-8")
            (fx["ui_dir"] / "index.html").write_text("<!doctype html><html><body>v99</body></html>\n", encoding="utf-8")
            st3, out3 = tmp / "stage3", tmp / "out3"
            cp3 = _run(
                [
                    "bash", str(build_mac),
                    "--stage-dir", str(st3), "--out-dir", str(out3),
                    "--fingerprint-cache", str(cache_dir),
                    "--core-build-dir", str(fx["empty_dir"]),
                    "--ui-dist-dir", str(fx["ui_dir"]),
                    "--shell-dist-dir", str(fx["shell_dir"]),
                    "--electron-app", str(fx["el_app"]),
                    "--skip-sign", "--no-dmg", "--no-zip",
                ],
                cwd=repo,
                env=env,
            )
            self.assertEqual(cp3.returncode, 0, f"Run 3 UI-only edit failed:\n{cp3.stdout}\n{cp3.stderr}")
            self.assertIn("CACHE_HIT_REUSE layer=core", cp3.stdout)
            self.assertIn("CACHE_MISS_REBUILD layer=desktop_ui", cp3.stdout)
            self.assertIn("v99", (st3 / "BotFlow.app" / "Contents" / "Resources" / "app" / "ui" / "index.html").read_text(encoding="utf-8"))

            # Run 4 (Sidecar/artifact tamper -> MUST MISS and refuse stale cache, then rebuild & heal sidecar)
            cached_core = cache_dir / "core" / "botflow-core"
            cached_core.write_bytes(cached_core.read_bytes() + b"TAMPER")
            st4, out4 = tmp / "stage4", tmp / "out4"
            cp4_refuse = _run(
                [
                    "bash", str(build_mac),
                    "--stage-dir", str(st4), "--out-dir", str(out4),
                    "--fingerprint-cache", str(cache_dir),
                    "--core-build-dir", str(fx["empty_dir"]),
                    "--ui-dist-dir", str(fx["empty_dir"]),
                    "--shell-dist-dir", str(fx["empty_dir"]),
                    "--electron-app", str(fx["el_app"]),
                    "--skip-sign", "--no-dmg", "--no-zip",
                ],
                cwd=repo,
                env=env,
            )
            self.assertNotEqual(cp4_refuse.returncode, 0, "tampered cached core must MISS and not reuse corrupt artifact")
            self.assertIn("CACHE_MISS_REBUILD layer=core", cp4_refuse.stdout)

            # Rebuild core from valid core_dir -> heals sidecar, then subsequent run hits again
            cp4_heal = _run(
                [
                    "bash", str(build_mac),
                    "--stage-dir", str(st4), "--out-dir", str(out4),
                    "--fingerprint-cache", str(cache_dir),
                    "--core-build-dir", str(fx["core_dir"]),
                    "--ui-dist-dir", str(fx["empty_dir"]),
                    "--shell-dist-dir", str(fx["empty_dir"]),
                    "--electron-app", str(fx["el_app"]),
                    "--skip-sign", "--no-dmg", "--no-zip",
                ],
                cwd=repo,
                env=env,
            )
            self.assertEqual(cp4_heal.returncode, 0, f"Run 4 heal failed:\n{cp4_heal.stdout}\n{cp4_heal.stderr}")
            self.assertIn("CACHE_MISS_REBUILD layer=core", cp4_heal.stdout)
            self.assertIn("CACHE_HIT_REUSE layer=desktop_ui", cp4_heal.stdout)

    def test_k_p1_5_mac_rc_local_build_stage_dir_post_stage_pass(self):
        """Case (k) [P1.5]: Production rc_local_build.sh build on Mac aligns --stage-dir and passes post-stage with 0 MANIFEST_MISSING."""
        if sys.platform != "darwin":
            return

        with tempfile.TemporaryDirectory(prefix="bf_t4d2_p15_") as td:
            tmp = Path(td)
            repo = _make_mini_repo(tmp)
            fx = self._prepare_mac_mock_inputs(tmp)
            head_sha = self._seed_mini_afar_lock(repo, fx["afar_sha"])
            afar_env = {"BOTFLOW_AFAR_HOST_BIN": str(fx["afar_bin"])}

            # Create local bare remote hosting approved RC ref & baseline ref
            bare = tmp / "bare_rc.git"
            _run(["git", "init", "--bare", "-q", str(bare)], cwd=tmp)
            _run(["git", "remote", "add", "local_rc", str(bare)], cwd=repo)
            rc_ref = "refs/heads/rc/t4-p15-mac"
            cp_push = _run(["git", "push", "-q", "local_rc", f"HEAD:{rc_ref}", "HEAD:refs/heads/feat/bf609-win-parity"], cwd=repo)
            self.assertEqual(cp_push.returncode, 0, cp_push.stderr)
            _run(["git", "fetch", "-q", "local_rc", "refs/heads/feat/bf609-win-parity:refs/remotes/origin/feat/bf609-win-parity"], cwd=repo)

            rc_sh = repo / "tools" / "rc_local_build.sh"
            cache_dir = tmp / "rc_cache"
            out1 = tmp / "rc_out1"

            # Cold rc_local_build.sh build -> passes post-stage with 0 MANIFEST_MISSING!
            cp1 = _run(
                [
                    "bash", str(rc_sh), "build",
                    "--repo", str(repo),
                    "--remote", "local_rc",
                    "--ref", rc_ref,
                    "--expected-sha", head_sha,
                    "--cache-dir", str(cache_dir),
                    "--out-dir", str(out1),
                    "--core-build-dir", str(fx["core_dir"]),
                    "--ui-dist-dir", str(fx["ui_dir"]),
                    "--shell-dist-dir", str(fx["shell_dir"]),
                    "--electron-app", str(fx["el_app"]),
                    "--skip-sign", "--no-dmg", "--no-zip",
                ],
                cwd=repo,
                env=afar_env,
            )
            self.assertEqual(cp1.returncode, 0, f"rc_local_build.sh build Run 1 failed:\n{cp1.stdout}\n{cp1.stderr}")
            self.assertIn("BUILD_AND_POST_STAGE_PASS", cp1.stdout)
            self.assertNotIn("MANIFEST_MISSING", cp1.stdout + cp1.stderr)
            manifest = out1 / "staging" / "BotFlow.app" / "Contents" / "Resources" / "release-manifest.json"
            self.assertTrue(manifest.is_file(), f"missing manifest at {manifest}")
            raw_m = manifest.read_bytes()
            self.assertFalse(raw_m.startswith(b"\xef\xbb\xbf"), "manifest must be UTF-8 without BOM")
            m_doc = json.loads(raw_m.decode("utf-8"))
            self.assertEqual(m_doc.get("git_sha"), head_sha)
            self.assertEqual(m_doc.get("version"), "3.0.0")
            self.assertEqual(m_doc.get("package_label"), "v3.0.0-rc.1")
            self.assertEqual(m_doc.get("branch_tier"), "trunk")
            self.assertEqual(m_doc.get("branch_ref"), rc_ref)

            # Warm rc_local_build.sh build -> hits BOTH core & desktop_ui cache and passes post-stage!
            out2 = tmp / "rc_out2"
            cp2 = _run(
                [
                    "bash", str(rc_sh), "build",
                    "--repo", str(repo),
                    "--remote", "local_rc",
                    "--ref", rc_ref,
                    "--expected-sha", head_sha,
                    "--cache-dir", str(cache_dir),
                    "--out-dir", str(out2),
                    "--core-build-dir", str(fx["empty_dir"]),
                    "--ui-dist-dir", str(fx["empty_dir"]),
                    "--shell-dist-dir", str(fx["empty_dir"]),
                    "--electron-app", str(fx["el_app"]),
                    "--skip-sign", "--no-dmg", "--no-zip",
                ],
                cwd=repo,
                env=afar_env,
            )
            self.assertEqual(cp2.returncode, 0, f"rc_local_build.sh build Run 2 (cache hit) failed:\n{cp2.stdout}\n{cp2.stderr}")
            self.assertIn("[rc-local] CACHE_HIT_REUSE layer=core", cp2.stdout)
            self.assertIn("[rc-local] CACHE_HIT_REUSE layer=desktop_ui", cp2.stdout)
            self.assertIn("BUILD_AND_POST_STAGE_PASS", cp2.stdout)

    def test_l_dao148_three_tier_version_labels_and_guards(self):
        """Case (l) [DAO-148]: 3-tier branch<->version suffix SSOT, zero-semver-bump guard, build_all_6/rc_local_build & VENDOR.txt."""
        vl_script = REPO_ROOT / "packaging" / "common" / "version_label.py"
        self.assertTrue(vl_script.is_file(), "packaging/common/version_label.py must exist")

        # 1. Real repo frozen semver = 3.1.0 & DM VENDOR.txt upstream_tag=v3.5.6-rc.1 + AGENTS.md DAO-148
        vendor_txt = (REPO_ROOT / "public" / "VENDOR.txt").read_text(encoding="utf-8")
        self.assertIn("upstream_tag=v3.5.6-rc.1", vendor_txt)
        agents_txt = (REPO_ROOT / "AGENTS.md").read_text(encoding="utf-8")
        self.assertIn("DAO-148", agents_txt)
        self.assertIn("packaging/common/version_label.py", agents_txt)

        # Cross-platform script parity checks
        for rel in (
            "packaging/mac/build_mac.sh",
            "packaging/win/build_win.ps1",
            "packaging/linux/build_linux.sh",
            "tools/rc_local_build.sh",
            "tools/rc_local_build.ps1",
        ):
            txt = (REPO_ROOT / rel).read_text(encoding="utf-8")
            self.assertIn("version_label.py", txt, f"{rel} must invoke version_label.py")
            self.assertIn("--check-no-semver-bump", txt, f"{rel} must enforce --check-no-semver-bump")
            if rel.startswith("packaging/"):
                for tok in ("package_label", "branch_tier", "branch_ref"):
                    self.assertIn(tok, txt, f"{rel} missing DAO-148 manifest field {tok}")

        with tempfile.TemporaryDirectory(prefix="bf_dao148_") as td:
            tmp = Path(td)
            repo = _make_mini_repo(tmp)
            # Upgrade mini_repo to multiline CMakeLists.txt + package.json 3.1.0 to mirror BotFlow_C
            (repo / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.16)\nproject(BotFlow\n  VERSION 3.1.0\n  LANGUAGES C)\n",
                encoding="utf-8",
            )
            (repo / "package.json").write_text('{"name":"botflow","version":"3.1.0"}\n', encoding="utf-8")
            (repo / "mobile").mkdir(exist_ok=True)
            (repo / "mobile" / "pubspec.yaml").write_text("name: botflow_mobile\nversion: 3.1.0+1\n", encoding="utf-8")
            (repo / "VERSION").write_text("3.1.0\n", encoding="utf-8")
            head_sha = _git_commit_all(repo, "set frozen 3.1.0")
            short7 = head_sha[:7]
            wrong7 = "0000000" if short7 != "0000000" else "1111111"

            def run_vl(*args, env=None):
                return _run([sys.executable, str(vl_script), "--repo", str(repo), *args], cwd=repo, env=env)

            # 2. proj/* tier: default 3.1.0-dev, --short-sha & env sha, explicit valid labels
            cp = run_vl("--branch", "proj/phase3")
            self.assertEqual(cp.returncode, 0, cp.stderr)
            doc = json.loads(cp.stdout)
            self.assertEqual(doc["base_version"], "3.1.0")
            self.assertEqual(doc["package_label"], "3.1.0-dev")
            self.assertEqual(doc["branch_tier"], "proj")
            self.assertEqual(doc["mode"], "dev")

            cp_sha = run_vl("--branch", "proj/phase3", "--short-sha")
            self.assertEqual(cp_sha.returncode, 0, cp_sha.stderr)
            self.assertEqual(json.loads(cp_sha.stdout)["package_label"], short7)

            cp_env_sha = run_vl("--branch", "proj/phase3", env={"BOTFLOW_DEV_LABEL_STYLE": "sha"})
            self.assertEqual(cp_env_sha.returncode, 0, cp_env_sha.stderr)
            self.assertEqual(json.loads(cp_env_sha.stdout)["package_label"], short7)

            for ok_lbl in ("3.1.0-dev", short7):
                cp_ok = run_vl("--branch", "proj/phase3", "--label", ok_lbl)
                self.assertEqual(cp_ok.returncode, 0, f"proj should accept {ok_lbl}: {cp_ok.stderr}")

            # proj/* tier forbidden labels & modes
            for bad_lbl in (
                "v3.1.0-rc.1", "3.1.0-rc.1", "3.1.0-rc1", "v3.1.0", "3.1.0", "3.2.0-dev",
                wrong7, "3.1.0-dev.1", "3.1.0-dev-rc1", "3.1.0-rc.1-dev",
                "3.1.0-dev+g1234567", "3.1.0-dev-dirty", "3.1.0-alpha", "3.1.0-beta", "3.1.0.dev",
            ):
                cp_bad = run_vl("--branch", "proj/phase3", "--label", bad_lbl)
                self.assertEqual(cp_bad.returncode, 1, f"proj must reject label {bad_lbl}")
                self.assertIn("[DAO-148]", cp_bad.stderr)
            for bad_mode in ("rc", "release"):
                cp_bm = run_vl("--branch", "proj/phase3", "--mode", bad_mode)
                self.assertEqual(cp_bm.returncode, 1, f"proj must reject --mode {bad_mode}")
                self.assertIn("[DAO-148]", cp_bm.stderr)

            # 3. trunk tier (trunk + intranet RC refs)
            for t_ref in ("trunk", "refs/heads/trunk", "origin/trunk", "refs/heads/rc/t4-demo", "refs/heads/feat/bf-709-rc1"):
                cp_t = run_vl("--ref", t_ref)
                self.assertEqual(cp_t.returncode, 0, f"trunk ref {t_ref} failed: {cp_t.stderr}")
                tdoc = json.loads(cp_t.stdout)
                self.assertEqual(tdoc["branch_tier"], "trunk")
                self.assertEqual(tdoc["package_label"], "v3.1.0-rc.1")
                self.assertEqual(tdoc["mode"], "rc")

            cp_rc2 = run_vl("--branch", "trunk", "--rc-num", "2")
            self.assertEqual(cp_rc2.returncode, 0, cp_rc2.stderr)
            self.assertEqual(json.loads(cp_rc2.stdout)["package_label"], "v3.1.0-rc.2")

            cp_rc3 = run_vl("--branch", "trunk", "--label", "v3.1.0-rc.3")
            self.assertEqual(cp_rc3.returncode, 0, cp_rc3.stderr)

            for bad_lbl in (
                "3.1.0-dev", short7, "v3.1.0", "3.1.0", "v3.1.0-rc.0", "v3.1.0-rc1",
                "3.1.0-rc.1", "v3.2.0-rc.1", "v3.1.0-rc.1-dev", "v3.1.0-rc.1+g123", "v3.1.0-rc.1-dirty",
            ):
                cp_bad = run_vl("--branch", "trunk", "--label", bad_lbl)
                self.assertEqual(cp_bad.returncode, 1, f"trunk must reject label {bad_lbl}")
                self.assertIn("[DAO-148]", cp_bad.stderr)
            for bad_mode in ("dev", "release"):
                cp_bm = run_vl("--branch", "trunk", "--mode", bad_mode)
                self.assertEqual(cp_bm.returncode, 1, f"trunk must reject --mode {bad_mode}")
                self.assertIn("[DAO-148]", cp_bm.stderr)

            # 4. main tier
            for m_ref in ("main", "refs/heads/main", "origin/main"):
                cp_m = run_vl("--ref", m_ref)
                self.assertEqual(cp_m.returncode, 0, f"main ref {m_ref} failed: {cp_m.stderr}")
                mdoc = json.loads(cp_m.stdout)
                self.assertEqual(mdoc["branch_tier"], "main")
                self.assertEqual(mdoc["package_label"], "v3.1.0")
                self.assertEqual(mdoc["mode"], "release")

            cp_norm = run_vl("--branch", "main", "--label", "3.1.0")
            self.assertEqual(cp_norm.returncode, 0, cp_norm.stderr)
            self.assertEqual(json.loads(cp_norm.stdout)["package_label"], "v3.1.0")

            for bad_lbl in ("3.1.0-dev", "v3.1.0-rc.1", short7, "v3.2.0", "v3.1.0+g123"):
                cp_bad = run_vl("--branch", "main", "--label", bad_lbl)
                self.assertEqual(cp_bad.returncode, 1, f"main must reject label {bad_lbl}")
                self.assertIn("[DAO-148]", cp_bad.stderr)
            for bad_mode in ("dev", "rc"):
                cp_bm = run_vl("--branch", "main", "--mode", bad_mode)
                self.assertEqual(cp_bm.returncode, 1, f"main must reject --mode {bad_mode}")
                self.assertIn("[DAO-148]", cp_bm.stderr)

            # 5. --check-no-semver-bump guard (unstaged & staged blocked on proj/trunk; allowed on main; build num +2 exempt)
            (repo / "mobile" / "pubspec.yaml").write_text("name: botflow_mobile\nversion: 3.1.0+2\n", encoding="utf-8")
            cp_buildnum = run_vl("--branch", "proj/phase3", "--check-no-semver-bump")
            self.assertEqual(cp_buildnum.returncode, 0, f"mobile +buildNumber should be exempt: {cp_buildnum.stderr}")
            (repo / "mobile" / "pubspec.yaml").write_text("name: botflow_mobile\nversion: 3.1.0+1\n", encoding="utf-8")

            (repo / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.16)\nproject(BotFlow\n  VERSION 3.1.0\n  LANGUAGES C)\n# harmless comment\n",
                encoding="utf-8",
            )
            cp_nonver = run_vl("--branch", "proj/phase3", "--check-no-semver-bump")
            self.assertEqual(cp_nonver.returncode, 0, f"non-semver CMake edit must pass: {cp_nonver.stderr}")

            (repo / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.16)\nproject(BotFlow\n  VERSION 3.2.0\n  LANGUAGES C)\n",
                encoding="utf-8",
            )
            for tier_br in ("proj/phase3", "trunk"):
                cp_bump = run_vl("--branch", tier_br, "--check-no-semver-bump")
                self.assertEqual(cp_bump.returncode, 1, f"unstaged semver bump must fail on {tier_br}")
                self.assertIn("[DAO-148]", cp_bump.stderr)
            cp_main_bump = run_vl("--branch", "main", "--check-no-semver-bump")
            self.assertEqual(cp_main_bump.returncode, 0, f"main must allow semver bump: {cp_main_bump.stderr}")

            # Staged bump also caught
            _run(["git", "add", "CMakeLists.txt"], cwd=repo)
            cp_staged = run_vl("--branch", "proj/phase3", "--check-no-semver-bump")
            self.assertEqual(cp_staged.returncode, 1, "staged semver bump must fail on proj")
            _run(["git", "reset", "-q", "HEAD", "CMakeLists.txt"], cwd=repo)
            _run(["git", "checkout", "-q", "--", "CMakeLists.txt"], cwd=repo)

            # 6. rc_local_build.sh push rejects proj/* local branch & dirty semver bump
            _run(["git", "remote", "add", "origin", "ssh://git@192.168.1.7:2222/example/botflow.git"], cwd=repo)
            _run(["git", "checkout", "-q", "-b", "proj/phase3"], cwd=repo)
            rc_sh = repo / "tools" / "rc_local_build.sh"
            cp_proj_rc = _run(
                ["bash", str(rc_sh), "push", "--repo", str(repo), "--remote", "origin", "--ref", "refs/heads/rc/t4-bad", "--dry-run", "--skip-live-electron"],
                cwd=repo,
            )
            self.assertEqual(cp_proj_rc.returncode, 1, "rc_local_build.sh push from proj/* must FAIL_CLOSED")
            self.assertIn("[DAO-148]", cp_proj_rc.stderr)

            # On macOS, build_mac.sh on proj/phase3 rejects --package-label v3.1.0-rc.1 fail-closed
            if sys.platform == "darwin":
                cp_mac_bad = _run(
                    ["bash", str(repo / "packaging" / "mac" / "build_mac.sh"), "--package-label", "v3.1.0-rc.1", "--no-dmg", "--no-zip"],
                    cwd=repo,
                    env={"BOTFLOW_BASELINE_REF": "HEAD"},
                )
                self.assertEqual(cp_mac_bad.returncode, 1, "build_mac.sh on proj/* must reject rc label")
                self.assertIn("[DAO-148]", cp_mac_bad.stderr)

        # 7. packaging/build_all_6.py --dry-run integration on real repo
        b6 = REPO_ROOT / "packaging" / "build_all_6.py"
        cp_b6_proj = _run([sys.executable, str(b6), "--branch", "proj/phase3", "--dry-run"])
        self.assertEqual(cp_b6_proj.returncode, 0, cp_b6_proj.stdout + cp_b6_proj.stderr)
        self.assertIn("tier=proj", cp_b6_proj.stdout)
        self.assertIn("package_label=3.1.0-dev", cp_b6_proj.stdout)
        self.assertIn("mode=dev", cp_b6_proj.stdout)

        cp_b6_bad = _run([sys.executable, str(b6), "--branch", "proj/phase3", "--mode", "rc", "--dry-run"])
        self.assertEqual(cp_b6_bad.returncode, 1, "build_all_6.py --mode rc on proj/phase3 must fail closed")
        self.assertIn("[DAO-148]", cp_b6_bad.stderr)

        cp_b6_trunk = _run([sys.executable, str(b6), "--branch", "trunk", "--mode", "rc", "--dry-run"])
        self.assertEqual(cp_b6_trunk.returncode, 0, cp_b6_trunk.stdout + cp_b6_trunk.stderr)
        self.assertIn("tier=trunk", cp_b6_trunk.stdout)
        self.assertIn("package_label=v3.1.0-rc.1", cp_b6_trunk.stdout)

        cp_b6_main = _run([sys.executable, str(b6), "--branch", "main", "--mode", "release", "--dry-run"])
        self.assertEqual(cp_b6_main.returncode, 0, cp_b6_main.stdout + cp_b6_main.stderr)
        self.assertIn("tier=main", cp_b6_main.stdout)
        self.assertIn("package_label=v3.1.0", cp_b6_main.stdout)

    def test_m_dao148_p2_fixes_and_mobile_semver_guards(self):
        """Case (m) [#43475 P2-1/2/3 + Train-1 FE-P2-3]: build_all_6 --rev tier, mobile/platform semver guard, ps1 BOTFLOW_RC_NUM & package.json."""
        vl_script = REPO_ROOT / "packaging" / "common" / "version_label.py"
        b6 = REPO_ROOT / "packaging" / "build_all_6.py"

        # 1. #43475 P2-1: build_all_6.py --rev trunk --mode rc --dry-run (WITHOUT --branch) resolves trunk tier
        cp_rev_trunk = _run([sys.executable, str(b6), "--rev", "trunk", "--mode", "rc", "--dry-run"])
        self.assertEqual(cp_rev_trunk.returncode, 0, cp_rev_trunk.stdout + cp_rev_trunk.stderr)
        self.assertIn("tier=trunk", cp_rev_trunk.stdout)
        self.assertIn("package_label=v3.1.0-rc.1", cp_rev_trunk.stdout)
        self.assertIn("mode=rc", cp_rev_trunk.stdout)

        cp_rev_trunk_bad = _run([sys.executable, str(b6), "--rev", "trunk", "--mode", "dev", "--dry-run"])
        self.assertEqual(cp_rev_trunk_bad.returncode, 1, "build_all_6.py --rev trunk --mode dev must fail closed")
        self.assertIn("[DAO-148]", cp_rev_trunk_bad.stderr)

        # Raw SHA --rev without --branch falls back to local HEAD (proj/phase3 -> proj / 3.1.0-dev)
        real_head = _run(["git", "rev-parse", "HEAD"], cwd=REPO_ROOT).stdout.strip()
        cp_rev_sha = _run([sys.executable, str(b6), "--rev", real_head[:8], "--dry-run"])
        self.assertEqual(cp_rev_sha.returncode, 0, cp_rev_sha.stdout + cp_rev_sha.stderr)
        self.assertIn("tier=proj", cp_rev_sha.stdout)
        self.assertIn("package_label=3.1.0-dev", cp_rev_sha.stdout)

        # 2. #43475 P2-2: mobile & platform semver files guarded, while store build numbers remain EXEMPT
        with tempfile.TemporaryDirectory(prefix="bf_dao148_p2_") as td:
            repo = _make_mini_repo(Path(td))
            (repo / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.16)\nproject(BotFlow\n  VERSION 3.1.0\n  LANGUAGES C)\n",
                encoding="utf-8",
            )
            (repo / "package.json").write_text('{"name":"botflow","version":"3.1.0"}\n', encoding="utf-8")
            (repo / "VERSION").write_text("3.1.0\n", encoding="utf-8")

            android_gradle = repo / "clients/mobile_shells/android/app/build.gradle.kts"
            android_gradle.parent.mkdir(parents=True, exist_ok=True)
            android_orig = 'android {\n  defaultConfig {\n    versionCode = 30100\n    versionName = "3.1.0"\n  }\n}\n'
            android_gradle.write_text(android_orig, encoding="utf-8")

            ios_pbx = repo / "clients/mobile_shells/ios/BotFlowTablet.xcodeproj/project.pbxproj"
            ios_pbx.parent.mkdir(parents=True, exist_ok=True)
            ios_orig = (
                "\t\t\t\tCURRENT_PROJECT_VERSION = 1;\n"
                "\t\t\t\tMARKETING_VERSION = 3.1.0;\n"
                "\t\t\t\tCURRENT_PROJECT_VERSION = 1;\n"
                "\t\t\t\tMARKETING_VERSION = 3.1.0;\n"
            )
            ios_pbx.write_text(ios_orig, encoding="utf-8")

            ohos_json5 = repo / "clients/mobile_shells/harmonyos/AppScope/app.json5"
            ohos_json5.parent.mkdir(parents=True, exist_ok=True)
            ohos_orig = '{\n  "app": {\n    "versionCode": 30100,\n    "versionName": "3.1.0"\n  }\n}\n'
            ohos_json5.write_text(ohos_orig, encoding="utf-8")

            mac_plist = repo / "packaging/mac/Info.plist"
            mac_orig = mac_plist.read_text(encoding="utf-8")

            win_nsi = repo / "packaging/win/installer.nsi"
            win_nsi.parent.mkdir(parents=True, exist_ok=True)
            win_orig = '!ifndef APP_VERSION\n  !define APP_VERSION "3.1.0"\n!endif\n'
            win_nsi.write_text(win_orig, encoding="utf-8")

            _git_commit_all(repo, "seed mobile and platform version files at 3.1.0")

            def check_bump(branch: str):
                return _run(
                    [sys.executable, str(vl_script), "--repo", str(repo), "--branch", branch, "--check-no-semver-bump"],
                    cwd=repo,
                )

            # 2a. Integer build-number bumps are EXEMPT on proj & trunk
            android_gradle.write_text(android_orig.replace("30100", "30101"), encoding="utf-8")
            ios_pbx.write_text(ios_orig.replace("CURRENT_PROJECT_VERSION = 1;", "CURRENT_PROJECT_VERSION = 2;"), encoding="utf-8")
            ohos_json5.write_text(ohos_orig.replace("30100", "30101"), encoding="utf-8")
            mac_plist.write_text(
                mac_orig.replace("<key>CFBundleVersion</key>\n  <string>1</string>", "<key>CFBundleVersion</key>\n  <string>2</string>"),
                encoding="utf-8",
            )
            for br in ("proj/phase3", "trunk"):
                cp_ex = check_bump(br)
                self.assertEqual(cp_ex.returncode, 0, f"integer build numbers must be exempt on {br}: {cp_ex.stderr}")
            _run(["git", "checkout", "-q", "--", "."], cwd=repo)

            # 2b. Semver bumps in EACH of the 5 files MUST fail closed on proj & trunk, and PASS on main
            bump_cases = (
                ("android build.gradle.kts", android_gradle, android_orig.replace('versionName = "3.1.0"', 'versionName = "3.2.0"')),
                ("ios project.pbxproj (2nd config)", ios_pbx, ios_orig.replace("MARKETING_VERSION = 3.1.0;\n", "MARKETING_VERSION = 3.1.0;\n", 1)[:-len("MARKETING_VERSION = 3.1.0;\n")] + "MARKETING_VERSION = 3.2.0;\n"),
                ("harmonyos app.json5", ohos_json5, ohos_orig.replace('"versionName": "3.1.0"', '"versionName": "3.2.0"')),
                ("mac Info.plist", mac_plist, mac_orig.replace("<key>CFBundleShortVersionString</key>\n  <string>3.1.0</string>", "<key>CFBundleShortVersionString</key>\n  <string>3.2.0</string>")),
                ("win installer.nsi", win_nsi, win_orig.replace('!define APP_VERSION "3.1.0"', '!define APP_VERSION "3.2.0"')),
            )
            for label, fpath, mutated in bump_cases:
                fpath.write_text(mutated, encoding="utf-8")
                for br in ("proj/phase3", "trunk"):
                    cp_fail = check_bump(br)
                    self.assertEqual(cp_fail.returncode, 1, f"{label} semver bump must fail closed on {br}")
                    self.assertIn("[DAO-148]", cp_fail.stderr)
                cp_main = check_bump("main")
                self.assertEqual(cp_main.returncode, 0, f"{label} semver bump must be allowed on main: {cp_main.stderr}")
                _run(["git", "checkout", "-q", "--", str(fpath.relative_to(repo))], cwd=repo)

        # 3. #43475 P2-3: build_win.ps1 & rc_local_build.ps1 BOTFLOW_RC_NUM env fallback parity
        for rel in ("packaging/win/build_win.ps1", "tools/rc_local_build.ps1"):
            txt = (REPO_ROOT / rel).read_text(encoding="utf-8")
            self.assertIn('$PSBoundParameters.ContainsKey("RcNum")', txt, f"{rel} missing RcNum bound check")
            self.assertIn("$env:BOTFLOW_RC_NUM", txt, f"{rel} missing BOTFLOW_RC_NUM env fallback")
            self.assertIn("[int]::TryParse", txt, f"{rel} missing fail-closed BOTFLOW_RC_NUM int parse")

        # 4. Train-1 FE-P2-3: package.json fe:check has 0 hardcoded msys64 path and supports BOTFLOW_PYTHON
        pkg_txt = (REPO_ROOT / "package.json").read_text(encoding="utf-8")
        self.assertNotIn("C:/msys64", pkg_txt, "package.json must not hardcode C:/msys64")
        self.assertIn("process.env.BOTFLOW_PYTHON", pkg_txt, "package.json fe:check must support BOTFLOW_PYTHON")


if __name__ == "__main__":
    unittest.main()
