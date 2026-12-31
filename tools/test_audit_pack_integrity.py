#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Unit tests for tools/audit_pack_integrity.py (BF-1097 fail-closed UX audit & pack integrity gate)."""

from __future__ import annotations

import hashlib
import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any


def _load_module() -> Any:
    mod_path = Path(__file__).resolve().parent / "audit_pack_integrity.py"
    spec = importlib.util.spec_from_file_location("botflow_audit_pack_integrity", mod_path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"failed to load {mod_path}")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


AUDITOR = _load_module()
SCRIPT_PATH = Path(__file__).resolve().parent / "audit_pack_integrity.py"


def _sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _make_base_pack(root: Path, num_images: int = 3) -> list[str]:
    """Create a clean evidence pack with distinct non-empty PNGs and valid SHA256SUMS.txt."""
    shots_dir = root / "shots"
    shots_dir.mkdir(parents=True, exist_ok=True)
    rels: list[str] = []
    sha_lines: list[str] = []
    for idx in range(1, num_images + 1):
        rel = f"shots/0{idx}_screen.png"
        payload = f"\x89PNG\r\n\x1a\nFAKE_PNG_UNIQUE_PAYLOAD_{idx:02d}".encode("latin1")
        fp = root / rel
        fp.write_bytes(payload)
        rels.append(rel)
        sha_lines.append(f"{_sha256_bytes(payload)}  {rel}")
    meta_rel = "meta.json"
    meta_bytes = json.dumps({"ok": True, "has_errors": False}, indent=2).encode("utf-8")
    (root / meta_rel).write_bytes(meta_bytes)
    sha_lines.append(f"{_sha256_bytes(meta_bytes)}  {meta_rel}")
    (root / "SHA256SUMS.txt").write_text("\n".join(sha_lines) + "\n", encoding="utf-8")
    return rels


def _valid_ux_ledger(shots: list[str]) -> dict[str, Any]:
    return {
        "schema_version": 1,
        "device": "test-device",
        "build_sha": "1df5ada2",
        "dimensions": {
            "duplicate_entrypoints": {
                "status": "PASS",
                "observations": "Audited wide and compact headers plus sidebar; confirmed single scan button in avatar popover.",
                "screenshots": [shots[0]],
            },
            "tap_feedback_haptics": {
                "status": "PASS",
                "observations": "Tapped Run Now on scheduled task and verified debounce lock, haptic trigger, and status toast.",
                "screenshots": [shots[1]],
            },
            "icon_theme_polish": {
                "status": "PASS",
                "observations": "Checked vendor SVG icons across dark and light themes; zero clipped strokes or low contrast.",
                "screenshots": [shots[min(2, len(shots) - 1)]],
            },
            "portrait_sheet_scroll_ergonomics": {
                "status": "PASS",
                "observations": "Dragged portrait bottom sheet smoothly to fullscreen and scrolled long message list cleanly.",
                "screenshots": [shots[0]],
            },
            "cross_orientation_parity": {
                "status": "PASS",
                "observations": "Rotated portrait to landscape and back; perspective toggle stayed synchronized with zero flicker.",
                "screenshots": [shots[1]],
            },
        },
    }


def _write_ledger(root: Path, payload: Any, rel: str = "ux_audit_ledger.json") -> Path:
    fp = root / rel
    fp.parent.mkdir(parents=True, exist_ok=True)
    fp.write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")
    return fp


class AuditPackIntegrityTests(unittest.TestCase):
    def test_backwards_compat_no_ux_flag_without_ledger_passes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _make_base_pack(root, num_images=2)
            res = AUDITOR.audit_dir(root, require_ux_audit=False)
            self.assertTrue(res["pass"])
            self.assertFalse(res["ux_audit_required"])
            self.assertFalse(res["ux_audit_present"])
            self.assertTrue(res["ux_audit_pass"])
            self.assertEqual(res["ux_audit_errors"], [])
            self.assertEqual(res["sha256_ok"], 3)
            self.assertEqual(res["json_false_booleans_for_manual_check"], [("meta.json", "has_errors")])

    def test_positive_full_ux_audit_passes_and_cli_exit_zero(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            shots = _make_base_pack(root, num_images=3)
            _write_ledger(root, _valid_ux_ledger(shots))

            res = AUDITOR.audit_dir(root, require_ux_audit=True)
            self.assertTrue(res["pass"], msg=res)
            self.assertTrue(res["ux_audit_required"])
            self.assertTrue(res["ux_audit_present"])
            self.assertTrue(res["ux_audit_pass"])
            self.assertEqual(res["ux_audit_errors"], [])
            self.assertEqual(res["ux_audit_dimensions_checked"], list(AUDITOR.MANDATORY_UX_DIMENSIONS))

            proc = subprocess.run(
                [sys.executable, str(SCRIPT_PATH), str(root), "--require-ux-audit"],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, msg=proc.stdout + proc.stderr)
            parsed = json.loads(proc.stdout)
            self.assertTrue(parsed["pass"])

    def test_positive_blocked_hw_dimension_with_valid_reason_passes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            shots = _make_base_pack(root, num_images=2)
            ledger = _valid_ux_ledger(shots)
            ledger["dimensions"]["cross_orientation_parity"] = {
                "status": "BLOCKED_HW",
                "observations": "Desktop monitor fixture is locked landscape-only; rotation check deferred to tablet track.",
                "blocked_reason": "Desktop monitor has fixed horizontal orientation without portrait pivot sensor.",
            }
            _write_ledger(root, ledger)
            res = AUDITOR.audit_dir(root, require_ux_audit=True)
            self.assertTrue(res["pass"], msg=res)

    def test_positive_top_level_dimensions_without_wrapper_passes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            shots = _make_base_pack(root, num_images=3)
            ledger = _valid_ux_ledger(shots)["dimensions"]
            _write_ledger(root, ledger)
            res = AUDITOR.audit_dir(root, require_ux_audit=True)
            self.assertTrue(res["pass"], msg=res)

    def test_positive_custom_ux_ledger_relpath_passes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            shots = _make_base_pack(root, num_images=3)
            _write_ledger(root, _valid_ux_ledger(shots), rel="reports/custom_ux.json")
            res = AUDITOR.audit_dir(root, require_ux_audit=True, ux_ledger_rel="reports/custom_ux.json")
            self.assertTrue(res["pass"], msg=res)

    def test_fail_status_requires_screenshots_and_passes_integrity_when_evidenced(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            shots = _make_base_pack(root, num_images=3)
            ledger = _valid_ux_ledger(shots)
            ledger["dimensions"]["tap_feedback_haptics"] = {
                "status": "FAIL",
                "observations": "Run Now button triggered request but produced zero haptic feedback or toast.",
                "screenshots": [shots[1]],
            }
            _write_ledger(root, ledger)
            res_ok = AUDITOR.audit_dir(root, require_ux_audit=True)
            self.assertTrue(res_ok["pass"], msg=res_ok)

            ledger["dimensions"]["tap_feedback_haptics"]["screenshots"] = []
            _write_ledger(root, ledger)
            res_bad = AUDITOR.audit_dir(root, require_ux_audit=True)
            self.assertFalse(res_bad["pass"])
            self.assertIn(
                "INVALID_SCREENSHOT_CITATION:tap_feedback_haptics:EMPTY",
                res_bad["ux_audit_errors"],
            )

    def test_reject_missing_ledger_when_required(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _make_base_pack(root, num_images=2)
            proc = subprocess.run(
                [sys.executable, str(SCRIPT_PATH), str(root), "--require-ux-audit"],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 1)
            parsed = json.loads(proc.stdout)
            self.assertFalse(parsed["pass"])
            self.assertFalse(parsed["ux_audit_pass"])
            self.assertTrue(any(e.startswith("MISSING_UX_LEDGER") for e in parsed["ux_audit_errors"]))

    def test_auto_validates_broken_ledger_even_without_require_flag(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _make_base_pack(root, num_images=2)
            (root / "ux_audit_ledger.json").write_text("{not-valid-json", encoding="utf-8")
            res = AUDITOR.audit_dir(root, require_ux_audit=False)
            self.assertTrue(res["ux_audit_present"])
            self.assertFalse(res["ux_audit_pass"])
            self.assertFalse(res["pass"])
            self.assertTrue(any(e.startswith("INVALID_UX_LEDGER_JSON") for e in res["ux_audit_errors"]))

    def test_reject_non_dict_ledger(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _make_base_pack(root, num_images=2)
            _write_ledger(root, ["not", "a", "dict"])
            res = AUDITOR.audit_dir(root, require_ux_audit=True)
            self.assertFalse(res["pass"])
            self.assertTrue(any(e.startswith("INVALID_UX_LEDGER_JSON") for e in res["ux_audit_errors"]))

    def test_reject_missing_dimension(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            shots = _make_base_pack(root, num_images=3)
            ledger = _valid_ux_ledger(shots)
            del ledger["dimensions"]["icon_theme_polish"]
            _write_ledger(root, ledger)
            res = AUDITOR.audit_dir(root, require_ux_audit=True)
            self.assertFalse(res["pass"])
            self.assertIn("MISSING_DIMENSION:icon_theme_polish", res["ux_audit_errors"])

    def test_reject_invalid_status(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            shots = _make_base_pack(root, num_images=3)
            ledger = _valid_ux_ledger(shots)
            ledger["dimensions"]["tap_feedback_haptics"]["status"] = "SKIPPED"
            _write_ledger(root, ledger)
            res = AUDITOR.audit_dir(root, require_ux_audit=True)
            self.assertFalse(res["pass"])
            self.assertIn("INVALID_STATUS:tap_feedback_haptics", res["ux_audit_errors"])

    def test_reject_short_and_boilerplate_observations(self) -> None:
        boilerplate_samples = [
            "ok",
            "LGTM",
            "   looks   good  ",
            "没问题",
            "short note",  # < 16 non-ws chars
            "   n / a   ",  # < 16 non-ws chars
            "通过。",
            "",
        ]
        for sample in boilerplate_samples:
            with self.subTest(sample=sample), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                shots = _make_base_pack(root, num_images=3)
                ledger = _valid_ux_ledger(shots)
                ledger["dimensions"]["duplicate_entrypoints"]["observations"] = sample
                _write_ledger(root, ledger)
                res = AUDITOR.audit_dir(root, require_ux_audit=True)
                self.assertFalse(res["pass"], msg=f"Should reject observation={sample!r}")
                self.assertIn(
                    "BOILERPLATE_OR_EMPTY_OBSERVATIONS:duplicate_entrypoints",
                    res["ux_audit_errors"],
                )

    def test_reject_duplicate_copy_pasted_observations(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            shots = _make_base_pack(root, num_images=3)
            ledger = _valid_ux_ledger(shots)
            shared = "Audited wide and compact headers plus sidebar; confirmed single scan button in avatar popover."
            ledger["dimensions"]["duplicate_entrypoints"]["observations"] = shared
            ledger["dimensions"]["icon_theme_polish"]["observations"] = "  " + shared.upper().replace(" ", "   ")
            _write_ledger(root, ledger)
            res = AUDITOR.audit_dir(root, require_ux_audit=True)
            self.assertFalse(res["pass"])
            self.assertTrue(any(e.startswith("DUPLICATE_OBSERVATIONS:") for e in res["ux_audit_errors"]))

    def test_reject_blocked_hw_missing_or_short_reason(self) -> None:
        for bad_reason in (None, "", "too short", "   no hw   "):
            with self.subTest(bad_reason=bad_reason), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                shots = _make_base_pack(root, num_images=2)
                ledger = _valid_ux_ledger(shots)
                entry: dict[str, Any] = {
                    "status": "BLOCKED_HW",
                    "observations": "Device cannot rotate on this test rig; hardware orientation test blocked.",
                }
                if bad_reason is not None:
                    entry["blocked_reason"] = bad_reason
                ledger["dimensions"]["cross_orientation_parity"] = entry
                _write_ledger(root, ledger)
                res = AUDITOR.audit_dir(root, require_ux_audit=True)
                self.assertFalse(res["pass"])
                self.assertIn("MISSING_BLOCKED_REASON:cross_orientation_parity", res["ux_audit_errors"])

    def test_reject_empty_or_invalid_screenshot_citations(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            shots = _make_base_pack(root, num_images=3)
            # Create a 0-byte png and a non-image txt file inside root, plus an external png outside root
            (root / "shots/empty.png").write_bytes(b"")
            (root / "shots/not_an_image.txt").write_text("hello", encoding="utf-8")
            with tempfile.TemporaryDirectory() as outside_td:
                outside_png = Path(outside_td) / "escape.png"
                outside_png.write_bytes(b"\x89PNG\r\n\x1a\nOUTSIDE_IMAGE")
                symlink_png = root / "shots/symlink_escape.png"
                symlink_png.symlink_to(outside_png)

                bad_cases: list[Any] = [
                    [],
                    ["shots/does_not_exist.png"],
                    ["shots/empty.png"],
                    ["shots/not_an_image.txt"],
                    ["../escape.png"],
                    ["shots/../../escape.png"],
                    [str(outside_png)],
                    ["\\shots\\01_screen.png"],
                    ["C:\\shots\\01_screen.png"],
                    ["shots/symlink_escape.png"],
                ]
                for bad_shots in bad_cases:
                    with self.subTest(bad_shots=bad_shots):
                        ledger = _valid_ux_ledger(shots)
                        ledger["dimensions"]["tap_feedback_haptics"]["screenshots"] = bad_shots
                        _write_ledger(root, ledger)
                        res = AUDITOR.audit_dir(root, require_ux_audit=True)
                        self.assertFalse(res["pass"], msg=f"Should reject screenshots={bad_shots!r}")
                        self.assertTrue(
                            any(
                                e.startswith("INVALID_SCREENSHOT_CITATION:tap_feedback_haptics:")
                                for e in res["ux_audit_errors"]
                            ),
                            msg=res["ux_audit_errors"],
                        )

    def test_reject_single_screenshot_gaming_across_all_dimensions(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            shots = _make_base_pack(root, num_images=3)
            ledger = _valid_ux_ledger(shots)
            for dim in AUDITOR.MANDATORY_UX_DIMENSIONS:
                ledger["dimensions"][dim]["screenshots"] = [shots[0]]
            _write_ledger(root, ledger)
            res = AUDITOR.audit_dir(root, require_ux_audit=True)
            self.assertFalse(res["pass"])
            self.assertTrue(
                any(e.startswith("INSUFFICIENT_DISTINCT_SCREENSHOTS") for e in res["ux_audit_errors"]),
                msg=res["ux_audit_errors"],
            )

    def test_original_integrity_checks_dupes_secrets_sha256(self) -> None:
        # Duplicate images
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            shots = _make_base_pack(root, num_images=2)
            dup = root / "shots/dup.png"
            dup.write_bytes((root / shots[0]).read_bytes())
            res = AUDITOR.audit_dir(root, require_ux_audit=False)
            self.assertFalse(res["pass"])
            self.assertEqual(len(res["byte_identical_dupes"]), 1)

        # Secret leak
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _make_base_pack(root, num_images=2)
            (root / "leak.log").write_text(
                "Authorization: Bearer abcdefghijklmnopqrstuvwxyz123456\n", encoding="utf-8"
            )
            res = AUDITOR.audit_dir(root, require_ux_audit=False)
            self.assertFalse(res["pass"])
            self.assertEqual(len(res["secret_leaks"]), 1)

        # SHA256 mismatch
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _make_base_pack(root, num_images=2)
            (root / "meta.json").write_text('{"tampered": true}\n', encoding="utf-8")
            res = AUDITOR.audit_dir(root, require_ux_audit=False)
            self.assertFalse(res["pass"])
            self.assertTrue(any("MISMATCH" in reason for _, reason in res["sha256_bad"]))

    def test_optional_env_smoke_pack_backward_compat(self) -> None:
        smoke_dir = os.environ.get("BOTFLOW_AUDIT_SMOKE_DIR", "").strip()
        if not smoke_dir:
            return
        smoke_path = Path(smoke_dir)
        self.assertTrue(smoke_path.is_dir(), msg=f"Smoke pack missing: {smoke_path}")
        proc_ok = subprocess.run(
            [sys.executable, str(SCRIPT_PATH), str(smoke_path)],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc_ok.returncode, 0, msg=proc_ok.stdout + proc_ok.stderr)
        proc_fail = subprocess.run(
            [sys.executable, str(SCRIPT_PATH), str(smoke_path), "--require-ux-audit"],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc_fail.returncode, 1, msg=proc_fail.stdout + proc_fail.stderr)
        parsed = json.loads(proc_fail.stdout)
        self.assertTrue(any(e.startswith("MISSING_UX_LEDGER") for e in parsed["ux_audit_errors"]))


if __name__ == "__main__":
    unittest.main()
