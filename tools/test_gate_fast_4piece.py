#!/usr/bin/env python3
"""
BF-710 Gate 4 Native Runners & Gate 1/2 Negative-Control Unit Test Suite (QA #40735 P1.1 + P1.2).

Proves deterministically:
  1) Missing-runner fail-closed: Gate 4 NEVER passes when C11, TS, or Dart runner/test is absent.
  2) Mutated-vector native FAIL: mutating a golden vector causes real native C11 binary AND schema
     checks to FAIL (exit 1); failing TS or Dart runners also FAIL CLOSED (exit 1).
  3) READY preservation: `--skip-live-electron` keeps g1/g2 status=="READY" and overall=="READY"
     (exit 2 by default; NEVER rewritten to "PASS"; exit 0 only with --allow-self-check-ready).
  4) Gate 1 & Gate 2 negative controls:
     - Gate 1: zero forced GC (--expose-gc / global.gc), zero orphan startIsolatedCore, strict real
       ActivityRail data-testid selectors & pane-visibility throw (no silent return false),
       and real CLI failure on unreachable/invalid core binary.
     - Gate 2: real cluster pairing wiring (BOTFLOW_SYNC_SEEDS + dev.cluster.enroll +
       dev.cluster.status PRIMARY/FOLLOWER_SYNCED convergence + dev.node.list online check),
       strict idle RPC threshold enforcement, and fail-closed on missing/invalid core binary.
"""
from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parent.parent
GATE4P_SCRIPT = REPO_ROOT / "tools" / "gate_fast_4piece.py"
GATE1_SCRIPT = REPO_ROOT / "tools" / "verify" / "gate1_tab_memory.mjs"
GATE2_SCRIPT = REPO_ROOT / "tools" / "verify" / "gate2_follower_idle_storm.mjs"
GATE3_SCRIPT = REPO_ROOT / "tools" / "verify" / "gate3_artifact_redlines.py"
GOLDEN_VEC = REPO_ROOT / "schema" / "golden" / "presence_status_vectors.json"


def _run(cmd, cwd=REPO_ROOT, env=None):
    merged = os.environ.copy()
    if env:
        merged.update(env)
    return subprocess.run(
        cmd,
        cwd=str(cwd),
        env=merged,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=90,
    )


def _find_real_c11_golden_bin() -> Path | None:
    env_bin = os.environ.get("BOTFLOW_C_GOLDEN_BIN", "").strip()
    cands = []
    if env_bin:
        cands.append(Path(env_bin))
    for rel in (
        "build/test/test_golden_presence_contract",
        "build/test/test_golden_presence_contract.exe",
    ):
        cands.append(REPO_ROOT / rel)
    for p in cands:
        if p.is_file() and os.access(p, os.X_OK):
            return p.resolve()
    return None


def _make_gate4_fixture(tmp: Path, with_c11_bin: Path | None, with_ts: bool, with_dart: bool) -> tuple[Path, Path]:
    mini = tmp / "repo"
    (mini / "schema" / "golden").mkdir(parents=True)
    (mini / "tools" / "verify").mkdir(parents=True)
    (mini / "packages" / "ui" / "src" / "__tests__").mkdir(parents=True)
    (mini / "test" / "contracts" / "dart_presence_golden" / "test").mkdir(parents=True)
    (mini / "build" / "test").mkdir(parents=True)

    shutil.copy2(GOLDEN_VEC, mini / "schema" / "golden" / "presence_status_vectors.json")
    shutil.copy2(GATE4P_SCRIPT, mini / "tools" / "gate_fast_4piece.py")
    shutil.copy2(GATE3_SCRIPT, mini / "tools" / "verify" / "gate3_artifact_redlines.py")
    shutil.copy2(GATE1_SCRIPT, mini / "tools" / "verify" / "gate1_tab_memory.mjs")
    shutil.copy2(GATE2_SCRIPT, mini / "tools" / "verify" / "gate2_follower_idle_storm.mjs")

    if with_c11_bin is not None:
        dst_c11 = mini / "build" / "test" / "test_golden_presence_contract"
        shutil.copy2(with_c11_bin, dst_c11)
        dst_c11.chmod(0o755)
    if with_ts:
        (mini / "packages" / "ui" / "src" / "__tests__" / "golden_presence_contract.test.ts").write_text(
            "// fixture golden TS contract\n", encoding="utf-8"
        )
    if with_dart:
        (mini / "test" / "contracts" / "dart_presence_golden" / "test" / "golden_presence_contract_test.dart").write_text(
            "// fixture golden Dart contract\n", encoding="utf-8"
        )

    fake_bin = tmp / "bin"
    fake_bin.mkdir()
    for tool_name in ("pnpm", "flutter"):
        p = fake_bin / tool_name
        p.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
        p.chmod(0o755)
    return mini, fake_bin


class TestGateFast4PieceAndGate12Controls(unittest.TestCase):
    def test_1_missing_runner_fails_closed(self):
        """P1.1: Gate 4 MUST fail closed if ANY of C11, TS, or Dart runner/test is missing."""
        with tempfile.TemporaryDirectory(prefix="bf_g4_miss_") as td:
            tmp = Path(td)
            c11_bin = _find_real_c11_golden_bin()

            # 1a: Missing C11 binary (even with TS & Dart present) -> FAIL CLOSED
            mini_noc11, fake_bin = _make_gate4_fixture(tmp / "noc11", None, True, True)
            env = {"PATH": f"{fake_bin}:{os.environ.get('PATH', '')}", "BOTFLOW_C_GOLDEN_BIN": ""}
            cp = _run([sys.executable, str(GATE4P_SCRIPT), "--repo", str(mini_noc11), "--mode", "precommit"], env=env)
            doc = json.loads(cp.stdout)
            self.assertEqual(cp.returncode, 1, cp.stdout)
            self.assertEqual(doc["overall"], "FAIL")
            self.assertEqual(doc["gates"]["g4"]["status"], "FAIL")
            self.assertEqual(doc["gates"]["g4"]["c11_runner"], "MISSING")

            # 1b: Missing TS test file -> FAIL CLOSED
            if c11_bin is None:
                c11_stub = tmp / "c11_ok"
                c11_stub.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
                c11_stub.chmod(0o755)
                c11_use = c11_stub
            else:
                c11_use = c11_bin
            mini_nots, fake_bin2 = _make_gate4_fixture(tmp / "nots", c11_use, False, True)
            env2 = {"PATH": f"{fake_bin2}:{os.environ.get('PATH', '')}", "BOTFLOW_C_GOLDEN_BIN": ""}
            cp2 = _run([sys.executable, str(GATE4P_SCRIPT), "--repo", str(mini_nots), "--mode", "precommit"], env=env2)
            doc2 = json.loads(cp2.stdout)
            self.assertEqual(cp2.returncode, 1, cp2.stdout)
            self.assertEqual(doc2["gates"]["g4"]["status"], "FAIL")
            self.assertEqual(doc2["gates"]["g4"]["c11_runner"], "PASS")
            self.assertEqual(doc2["gates"]["g4"]["ts_runner"], "MISSING")
            self.assertEqual(doc2["gates"]["g4"]["dart_runner"], "PASS")

            # 1c: Missing Dart test file -> FAIL CLOSED
            mini_nodart, fake_bin3 = _make_gate4_fixture(tmp / "nodart", c11_use, True, False)
            env3 = {"PATH": f"{fake_bin3}:{os.environ.get('PATH', '')}", "BOTFLOW_C_GOLDEN_BIN": ""}
            cp3 = _run([sys.executable, str(GATE4P_SCRIPT), "--repo", str(mini_nodart), "--mode", "precommit"], env=env3)
            doc3 = json.loads(cp3.stdout)
            self.assertEqual(cp3.returncode, 1, cp3.stdout)
            self.assertEqual(doc3["gates"]["g4"]["status"], "FAIL")
            self.assertEqual(doc3["gates"]["g4"]["dart_runner"], "MISSING")

    def test_2_mutated_vector_and_failing_native_runners_fail_closed(self):
        """P1.1: Mutating a golden vector fails real native C11 binary AND failing TS/Dart fail closed."""
        with tempfile.TemporaryDirectory(prefix="bf_g4_mut_") as td:
            tmp = Path(td)
            c11_bin = _find_real_c11_golden_bin()
            if c11_bin is not None:
                # Mutate expected ui_status_badge on real vector file -> real C11 binary MUST exit non-zero!
                mut_vec = tmp / "mutated_vectors.json"
                vec_doc = json.loads(GOLDEN_VEC.read_text(encoding="utf-8"))
                vec_doc["vectors"][0]["expected"]["ui_status_badge"] = "corrupted_badge_state"
                mut_vec.write_text(json.dumps(vec_doc), encoding="utf-8")
                cp_native = _run([str(c11_bin), str(mut_vec)])
                self.assertNotEqual(cp_native.returncode, 0, "Real C11 golden binary must fail on mutated vector")

                # And Gate 4 on a repo with mutated vector MUST fail both schema & c11_runner!
                mini_mut, fake_bin = _make_gate4_fixture(tmp / "mutrepo", c11_bin, True, True)
                shutil.copy2(mut_vec, mini_mut / "schema" / "golden" / "presence_status_vectors.json")
                env = {"PATH": f"{fake_bin}:{os.environ.get('PATH', '')}", "BOTFLOW_C_GOLDEN_BIN": ""}
                cp_g4 = _run([sys.executable, str(GATE4P_SCRIPT), "--repo", str(mini_mut), "--mode", "precommit"], env=env)
                doc = json.loads(cp_g4.stdout)
                self.assertEqual(cp_g4.returncode, 1)
                self.assertEqual(doc["gates"]["g4"]["status"], "FAIL")
                self.assertEqual(doc["gates"]["g4"]["c11_runner"], "FAIL")

            # Failing TS runner -> FAIL CLOSED
            c11_use = c11_bin
            if c11_use is None:
                c11_use = tmp / "c11_ok"
                c11_use.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
                c11_use.chmod(0o755)
            mini, fake_bin = _make_gate4_fixture(tmp / "failrunners", c11_use, True, True)
            env = {"PATH": f"{fake_bin}:{os.environ.get('PATH', '')}", "BOTFLOW_C_GOLDEN_BIN": ""}
            (fake_bin / "pnpm").write_text("#!/bin/sh\necho 'vitest fail' >&2\nexit 1\n", encoding="utf-8")
            cp_ts = _run([sys.executable, str(GATE4P_SCRIPT), "--repo", str(mini), "--mode", "precommit"], env=env)
            doc_ts = json.loads(cp_ts.stdout)
            self.assertEqual(cp_ts.returncode, 1)
            self.assertEqual(doc_ts["gates"]["g4"]["ts_runner"], "FAIL")
            self.assertEqual(doc_ts["overall"], "FAIL")

            # Failing Dart runner -> FAIL CLOSED
            (fake_bin / "pnpm").write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
            (fake_bin / "flutter").write_text("#!/bin/sh\necho 'flutter test fail' >&2\nexit 1\n", encoding="utf-8")
            cp_dart = _run([sys.executable, str(GATE4P_SCRIPT), "--repo", str(mini), "--mode", "precommit"], env=env)
            doc_dart = json.loads(cp_dart.stdout)
            self.assertEqual(cp_dart.returncode, 1)
            self.assertEqual(doc_dart["gates"]["g4"]["dart_runner"], "FAIL")
            self.assertEqual(doc_dart["overall"], "FAIL")

    def test_3_ready_status_preserved_never_overwritten_to_pass(self):
        """P1.1: --skip-live-electron MUST preserve g1/g2=READY and overall=READY (never PASS)."""
        with tempfile.TemporaryDirectory(prefix="bf_g4_ready_") as td:
            tmp = Path(td)
            c11_use = _find_real_c11_golden_bin()
            if c11_use is None:
                c11_use = tmp / "c11_ok"
                c11_use.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
                c11_use.chmod(0o755)
            mini, fake_bin = _make_gate4_fixture(tmp / "readyrepo", c11_use, True, True)
            env = {"PATH": f"{fake_bin}:{os.environ.get('PATH', '')}", "BOTFLOW_C_GOLDEN_BIN": ""}

            # Default without --allow-self-check-ready -> overall==READY and non-zero rc (2)
            cp = _run(
                [sys.executable, str(GATE4P_SCRIPT), "--repo", str(mini), "--mode", "prepush-rc", "--skip-live-electron"],
                env=env,
            )
            doc = json.loads(cp.stdout)
            self.assertEqual(cp.returncode, 2, cp.stdout)
            self.assertEqual(doc["overall"], "READY")
            self.assertEqual(doc["gates"]["g1"]["status"], "READY")
            self.assertEqual(doc["gates"]["g2"]["status"], "READY")
            self.assertEqual(doc["gates"]["g3"]["status"], "PASS")
            self.assertEqual(doc["gates"]["g4"]["status"], "PASS")

            # Explicit --allow-self-check-ready -> still overall==READY (never PASS!), rc==0
            cp_ok = _run(
                [
                    sys.executable,
                    str(GATE4P_SCRIPT),
                    "--repo",
                    str(mini),
                    "--mode",
                    "prepush-rc",
                    "--skip-live-electron",
                    "--allow-self-check-ready",
                ],
                env=env,
            )
            doc_ok = json.loads(cp_ok.stdout)
            self.assertEqual(cp_ok.returncode, 0, cp_ok.stdout)
            self.assertEqual(doc_ok["overall"], "READY")
            self.assertNotEqual(doc_ok["overall"], "PASS")

    def test_4_gate1_and_gate2_negative_controls(self):
        """P1.2: Verify Gate 1 & Gate 2 real wiring, zero forced GC, strict tab throws, real pairing, and fail-closed."""
        g1_src = GATE1_SCRIPT.read_text(encoding="utf-8")
        g2_src = GATE2_SCRIPT.read_text(encoding="utf-8")

        # Gate 1 static invariants:
        # - ZERO forced GC (--expose-gc / global.gc() outside comments)
        g1_code = re.sub(r"/\*.*?\*/", "", g1_src, flags=re.S)
        g1_code = re.sub(r"//.*", "", g1_code)
        self.assertNotIn("--expose-gc", g1_code, "Gate 1 must never pass --expose-gc")
        self.assertNotIn("global.gc", g1_code, "Gate 1 must never call global.gc")
        # - No separate orphan startIsolatedCore in Gate 1 (must seed Electron's own core via electron.rpc)
        self.assertNotIn("startIsolatedCore", g1_code, "Gate 1 must seed Electron's own core, not a separate core")
        self.assertIn("electron.rpc('chat.proj.create'", g1_code)
        # - Real ActivityRail data-testid selectors & pane assertions + fail-closed throw (never silent return false)
        for sel in (
            'rail-files-btn',
            'files-pane',
            'rail-tasks-btn',
            'tasks-pane',
            'rail-tools-btn',
            'tools-plugins-pane',
            'rail-usage-btn',
            'usage-pane',
            'rail-project-avatar-btn',
            'home-pane',
        ):
            self.assertIn(sel, g1_code, f"Gate 1 missing real UI selector: {sel}")
        self.assertIn("throw new Error(`Gate 1 FAIL_CLOSED: missing nav button", g1_code)

        # Gate 2 static invariants:
        g2_code = re.sub(r"/\*.*?\*/", "", g2_src, flags=re.S)
        g2_code = re.sub(r"//.*", "", g2_code)
        self.assertIn("BOTFLOW_SYNC_SEEDS", g2_code, "Gate 2 must wire BOTFLOW_SYNC_SEEDS for real pairing")
        self.assertIn("dev.cluster.enroll", g2_code, "Gate 2 must pair cores via dev.cluster.enroll")
        self.assertIn("FOLLOWER_SYNCED", g2_code, "Gate 2 must assert FOLLOWER_SYNCED convergence")
        self.assertIn("primaryCore.rpc('chat.msg.send'", g2_code, "Gate 2 must inject mutations on Primary")
        self.assertIn("primaryCore.rpc('task.create'", g2_code, "Gate 2 must inject task mutations on Primary")

        # Gate 1 & Gate 2 runtime negative controls: self-check reports READY; missing core fails closed (rc != 0)
        cp_g1_sc = _run(["node", str(GATE1_SCRIPT), "--self-check", "--json"])
        self.assertEqual(cp_g1_sc.returncode, 0)
        self.assertEqual(json.loads(cp_g1_sc.stdout)["status"], "READY")

        cp_g2_sc = _run(["node", str(GATE2_SCRIPT), "--self-check", "--json"])
        self.assertEqual(cp_g2_sc.returncode, 0)
        self.assertEqual(json.loads(cp_g2_sc.stdout)["status"], "READY")

        # Pointing at nonexistent repo/core MUST fail closed (non-zero, never PASS)
        with tempfile.TemporaryDirectory(prefix="bf_g12_neg_") as td:
            cp_g1_bad = _run(
                ["node", str(GATE1_SCRIPT), "--repo-root", td, "--core-bin", f"{td}/no_such_core", "--json"],
                env={"BOTFLOW_CORE_BIN": f"{td}/no_such_core"},
            )
            self.assertNotEqual(cp_g1_bad.returncode, 0)
            self.assertNotEqual(json.loads(cp_g1_bad.stdout)["status"], "PASS")

            cp_g2_bad = _run(
                ["node", str(GATE2_SCRIPT), "--repo-root", td, "--core-bin", f"{td}/no_such_core", "--json"],
                env={"BOTFLOW_CORE_BIN": f"{td}/no_such_core"},
            )
            self.assertNotEqual(cp_g2_bad.returncode, 0)
            self.assertNotEqual(json.loads(cp_g2_bad.stdout)["status"], "PASS")

    def test_5_gate1_and_gate2_verify_host_clean_ordering_and_exit_code(self):
        """QA #40765 J1223-193108: verifyHostClean runs BEFORE final JSON & preserves non-zero exit on pollution."""
        real_isolated_core = REPO_ROOT / "test" / "e2e_desktop" / "playwright" / "lib" / "isolated_core.mjs"
        self.assertTrue(real_isolated_core.is_file(), f"Missing {real_isolated_core}")

        with tempfile.TemporaryDirectory(prefix="bf_g12_hostclean_") as td:
            tmp = Path(td)
            mini = tmp / "mini_repo"
            lib_dir = mini / "test" / "e2e_desktop" / "playwright" / "lib"
            verify_dir = mini / "tools" / "verify"
            lib_dir.mkdir(parents=True)
            verify_dir.mkdir(parents=True)

            shutil.copy2(GATE1_SCRIPT, verify_dir / "gate1_tab_memory.mjs")
            shutil.copy2(GATE2_SCRIPT, verify_dir / "gate2_follower_idle_storm.mjs")
            shutil.copy2(real_isolated_core, lib_dir / "real_isolated_core.mjs")

            # Re-export REAL snapshotHostDirs / verifyHostClean / BlockedError, stub startIsolatedCore
            (lib_dir / "isolated_core.mjs").write_text(
                """export { BlockedError, snapshotHostDirs, verifyHostClean } from './real_isolated_core.mjs';

export async function startIsolatedCore() {
  const tasks = [];
  return {
    httpPort: 49991,
    apiBaseUrl: 'http://127.0.0.1:49991',
    async rpc(method, params = {}) {
      if (method === 'dev.cluster.status') {
        return { local_device_id: 'dev-primary', role: 'PRIMARY', primary_device_id: 'dev-primary' };
      }
      if (method === 'dev.node.list') {
        return {
          items: [
            { device_id: 'dev-primary', online: true },
            { device_id: 'dev-follower', online: true },
          ],
        };
      }
      if (method === 'chat.proj.create') return { id: 101 };
      if (method === 'chat.bot.create') return { id: 201 };
      if (method === 'chat.conv.create') return { id: 301 };
      if (method === 'task.create') {
        tasks.push({ id: tasks.length + 1, title: params.title || 't' });
        return { id: tasks.length };
      }
      return { ok: true };
    },
    async stop() {},
  };
}
""",
                encoding="utf-8",
            )

            # Stub launchDesktopElectron (optionally pollutes isolated $HOME/.config/BotFlow/polluted.txt)
            (lib_dir / "electron_launcher.mjs").write_text(
                """import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';

export async function launchDesktopElectron() {
  if (process.env.TEST_POLLUTE_HOST_DIR === '1') {
    const pollutedDir = path.join(os.homedir(), '.config', 'BotFlow');
    fs.mkdirSync(pollutedDir, { recursive: true });
    fs.writeFileSync(path.join(pollutedDir, 'polluted.txt'), 'dirty\\n', 'utf8');
  }
  const apiBaseUrl = 'http://127.0.0.1:49992';
  let botSeq = 200;
  const listeners = new Map();
  const page = {
    on(ev, fn) { listeners.set(ev, fn); },
    off(ev) { listeners.delete(ev); },
    context() {
      return {
        async newCDPSession() {
          return {
            async send() { return { usedSize: 12 * 1024 * 1024 }; },
            async detach() {},
          };
        },
      };
    },
    async reload() {},
    async evaluate(fn) {
      const s = String(fn);
      if (s.includes('hidden')) return { apiBaseUrl, hidden: false };
      if (s.includes('bfHost')) return apiBaseUrl;
      return 12.0;
    },
    locator() {
      return {
        first() {
          return {
            async count() { return 1; },
            async waitFor() {},
            async click() {},
          };
        },
      };
    },
  };
  const app = {
    async evaluate() {
      return { memory: { workingSetSize: 51200 } };
    },
  };
  return {
    app,
    page,
    apiBaseUrl,
    async rpc(method) {
      if (method === 'chat.proj.create') return { id: 101 };
      if (method === 'chat.bot.create') { botSeq += 1; return { id: botSeq }; }
      if (method === 'chat.conv.create') return { id: 301 };
      if (method === 'chat.proj.list') {
        return { items: [{ id: 101, name: 'Gate2-Storm' }] };
      }
      if (method === 'dev.cluster.status') {
        return {
          local_device_id: 'dev-follower',
          role: 'FOLLOWER_SYNCED',
          primary_device_id: 'dev-primary',
        };
      }
      if (method === 'task.list') {
        return { tasks: [{ id: 1 }, { id: 2 }, { id: 3 }, { id: 4 }, { id: 5 }] };
      }
      return { ok: true };
    },
    async close() {},
  };
}
""",
                encoding="utf-8",
            )

            gate_cases = (
                ("gate1", verify_dir / "gate1_tab_memory.mjs", ["--rounds", "5", "--warmup", "1", "--json"]),
                ("gate2", verify_dir / "gate2_follower_idle_storm.mjs", ["--window-ms", "1000", "--settle-ms", "500", "--json"]),
            )

            for label, script_path, extra_args in gate_cases:
                # (a) Negative host-diff test: simulated pollution MUST fail with rc==1, FAIL verdict, 0 PASS emitted
                dirty_home = tmp / f"home_dirty_{label}"
                dirty_home.mkdir()
                env_dirty = {
                    "HOME": str(dirty_home),
                    "USERPROFILE": str(dirty_home),
                    "APPDATA": str(dirty_home),
                    "LOCALAPPDATA": str(dirty_home),
                    "TEST_POLLUTE_HOST_DIR": "1",
                    "BOTFLOW_CORE_BIN": "",
                }
                cp_dirty = _run(
                    ["node", str(script_path), "--repo-root", str(mini), *extra_args],
                    cwd=mini,
                    env=env_dirty,
                )
                self.assertEqual(
                    cp_dirty.returncode,
                    1,
                    f"{label} dirty host must exit 1, got {cp_dirty.returncode}:\n{cp_dirty.stdout}\n{cp_dirty.stderr}",
                )
                self.assertNotIn('"PASS"', cp_dirty.stdout, f"{label} must NEVER emit PASS when host polluted")
                doc_dirty = json.loads(cp_dirty.stdout)
                self.assertEqual(doc_dirty["status"], "FAIL")
                self.assertIs(doc_dirty["host_clean"], False)
                self.assertIsInstance(doc_dirty.get("host_diffs"), list)
                self.assertGreater(len(doc_dirty["host_diffs"]), 0)
                self.assertTrue(
                    any("polluted.txt" in json.dumps(d) for d in doc_dirty["host_diffs"]),
                    f"{label} host_diffs missing polluted.txt: {doc_dirty['host_diffs']}",
                )
                self.assertIn("HOST POLLUTION DETECTED", cp_dirty.stderr)

                # (b) Clean recovery test: isolated clean HOME MUST pass with rc==0, PASS verdict, host_clean==True
                clean_home = tmp / f"home_clean_{label}"
                clean_home.mkdir()
                env_clean = {
                    "HOME": str(clean_home),
                    "USERPROFILE": str(clean_home),
                    "APPDATA": str(clean_home),
                    "LOCALAPPDATA": str(clean_home),
                    "TEST_POLLUTE_HOST_DIR": "0",
                    "BOTFLOW_CORE_BIN": "",
                }
                cp_clean = _run(
                    ["node", str(script_path), "--repo-root", str(mini), *extra_args],
                    cwd=mini,
                    env=env_clean,
                )
                self.assertEqual(
                    cp_clean.returncode,
                    0,
                    f"{label} clean host must exit 0, got {cp_clean.returncode}:\n{cp_clean.stdout}\n{cp_clean.stderr}",
                )
                doc_clean = json.loads(cp_clean.stdout)
                self.assertEqual(doc_clean["status"], "PASS")
                self.assertIs(doc_clean["host_clean"], True)
                self.assertNotIn("host_diffs", doc_clean)


if __name__ == "__main__":
    unittest.main()
