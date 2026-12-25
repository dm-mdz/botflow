#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Unit tests for tools/export_oss.py workflow security & generic privacy gates."""

from __future__ import annotations

import importlib.util
import os
import tempfile
import unittest
from pathlib import Path
from typing import Any
from unittest import mock


def _load_export_oss() -> Any:
    mod_path = Path(__file__).resolve().parent / "export_oss.py"
    spec = importlib.util.spec_from_file_location("botflow_export_oss", mod_path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"failed to load {mod_path}")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


EXPORT_OSS = _load_export_oss()


class ExportOssWorkflowAndPrivacyTests(unittest.TestCase):
    def test_valid_minimal_ci_and_release_workflows_pass(self) -> None:
        ci_yml = (
            "name: CI\n"
            "on: [push, pull_request]\n"
            "jobs:\n"
            "  build:\n"
            "    runs-on: ubuntu-latest\n"
            "    steps:\n"
            "      - uses: actions/checkout@v4\n"
            "      - uses: actions/upload-artifact@v4\n"
            "      - uses: actions/download-artifact@v4\n"
            "      - run: codesign --verify --strict ./app\n"
            "      - run: codesign --force --sign - ./app\n"
        )
        release_yml = (
            "name: Release Draft\n"
            "on: [workflow_dispatch]\n"
            "jobs:\n"
            "  draft:\n"
            "    runs-on: ubuntu-latest\n"
            "    steps:\n"
            "      - uses: actions/checkout@v4\n"
            "      - uses: actions/download-artifact@v4\n"
            "      - run: |\n"
            "          if DRAFT=\"$(gh release view v3.0.0 --json isDraft --jq '.isDraft')\"; then\n"
            "            if [ \"${DRAFT}\" != \"true\" ]; then\n"
            "              exit 1\n"
            "            fi\n"
            "            gh release upload v3.0.0 dist/a.zip --clobber\n"
            "            gh release edit v3.0.0 --draft\n"
            "          else\n"
            "            gh release create v3.0.0 dist/a.zip \\\n"
            "              --draft\n"
            "          fi\n"
        )
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            wf = root / ".github/workflows"
            wf.mkdir(parents=True, exist_ok=True)
            (wf / "ci.yml").write_text(ci_yml, encoding="utf-8")
            (wf / "release.yml").write_text(release_yml, encoding="utf-8")
            _, violations = EXPORT_OSS.scan_content(
                root, [".github/workflows/ci.yml", ".github/workflows/release.yml"]
            )
            self.assertEqual(violations, [])

    def test_disallowed_actions_rejected_strict_3_action_allowlist(self) -> None:
        cases = [
            "actions/setup-python@v5",
            "actions/setup-node@v4",
            "third-party/custom-action@v1",
            "actions/checkout@main",
        ]
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            wf = root / ".github/workflows"
            wf.mkdir(parents=True, exist_ok=True)
            for idx, action in enumerate(cases):
                rel = f".github/workflows/bad_{idx}.yml"
                (root / rel).write_text(f"steps:\n  - uses: {action}\n", encoding="utf-8")
                _, violations = EXPORT_OSS.scan_content(root, [rel])
                self.assertTrue(
                    any("[CONTENT_WORKFLOW_USES]" in v for v in violations),
                    f"expected CONTENT_WORKFLOW_USES for {action}, got {violations}",
                )

    def test_signing_params_and_non_adhoc_codesign_rejected(self) -> None:
        bad_cmds = [
            "tool --sign cert.p12",
            "tool --pfx cert.pfx",
            "tool --thumbprint ABCD1234",
            "tool --notarize app.dmg",
            "signtool sign /f cert.pfx app.exe",
            "apksigner sign --ks release.jks app.apk",
            "keytool -keystore release.jks",
            'codesign -s "Developer ID Application: Example" app.app',
            'codesign --sign "Apple Distribution" app.app',
        ]
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            wf = root / ".github/workflows"
            wf.mkdir(parents=True, exist_ok=True)
            for idx, cmd in enumerate(bad_cmds):
                rel = f".github/workflows/sign_{idx}.yml"
                (root / rel).write_text(f"steps:\n  - run: {cmd}\n", encoding="utf-8")
                _, violations = EXPORT_OSS.scan_content(root, [rel])
                self.assertTrue(
                    any("[CONTENT_WORKFLOW_SIGNING]" in v for v in violations),
                    f"expected CONTENT_WORKFLOW_SIGNING for {cmd!r}, got {violations}",
                )

    def test_secrets_and_pull_request_target_rejected(self) -> None:
        sec_ref = "sec" + "rets.SIGNING_KEY"
        pr_evt = "pull_" + "request_target"
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            wf = root / ".github/workflows"
            wf.mkdir(parents=True, exist_ok=True)
            rel = ".github/workflows/ci.yml"
            (root / rel).write_text(
                f"on: [{pr_evt}]\nsteps:\n  - run: echo ${{{{ {sec_ref} }}}}\n",
                encoding="utf-8",
            )
            _, violations = EXPORT_OSS.scan_content(root, [rel])
            self.assertTrue(any("[CONTENT_WORKFLOW_SECRET]" in v for v in violations), violations)
            self.assertTrue(any("[CONTENT_WORKFLOW_PR_TARGET]" in v for v in violations), violations)

    def test_release_yml_requires_operative_isdraft_guard_before_upload(self) -> None:
        comment_only = (
            "steps:\n"
            "  - uses: actions/checkout@v4\n"
            "  - run: |\n"
            "      # gh release view v3.0.0 --json isDraft != \"true\" exit 1\n"
            "      gh release upload v3.0.0 dist/a.zip\n"
            "      gh release create v3.0.0 dist/a.zip --draft\n"
        )
        post_upload_guard = (
            "steps:\n"
            "  - uses: actions/checkout@v4\n"
            "  - run: |\n"
            "      gh release upload v3.0.0 dist/a.zip --clobber\n"
            "      DRAFT=\"$(gh release view v3.0.0 --json isDraft --jq '.isDraft')\"\n"
            "      if [ \"${DRAFT}\" != \"true\" ]; then exit 1; fi\n"
            "      gh release create v3.0.0 dist/a.zip --draft\n"
        )
        missing_create_draft = (
            "steps:\n"
            "  - uses: actions/checkout@v4\n"
            "  - run: |\n"
            "      DRAFT=\"$(gh release view v3.0.0 --json isDraft --jq '.isDraft')\"\n"
            "      if [ \"${DRAFT}\" != \"true\" ]; then exit 1; fi\n"
            "      gh release create v3.0.0 dist/a.zip\n"
        )
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            wf = root / ".github/workflows"
            wf.mkdir(parents=True, exist_ok=True)
            rel = ".github/workflows/release.yml"
            for label, body in [
                ("comment_only", comment_only),
                ("post_upload_guard", post_upload_guard),
                ("missing_create_draft", missing_create_draft),
            ]:
                (root / rel).write_text(body, encoding="utf-8")
                _, violations = EXPORT_OSS.scan_content(root, [rel])
                self.assertTrue(
                    any("[CONTENT_WORKFLOW_RELEASE_DRAFT]" in v for v in violations),
                    f"expected CONTENT_WORKFLOW_RELEASE_DRAFT for {label}, got {violations}",
                )

    def test_generic_privacy_udid_local_email_and_env_denylist(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "clean.txt").write_text(
                "00000000-0000000000000000 dev@example.com test@botflow.local\n",
                encoding="utf-8",
            )
            (root / "bad_udid.txt").write_text(
                "id=" + "12345678-" + "1234567890abcdef\n", encoding="utf-8"
            )
            (root / "bad_email.txt").write_text(
                "mail=" + "dev@" + "host.local\n", encoding="utf-8"
            )
            (root / "bad_custom.txt").write_text("private_codename_42\n", encoding="utf-8")
            deny = root / "deny.txt"
            deny.write_text("# comment\nprivate_codename_42\n", encoding="utf-8")

            prev = os.environ.get(EXPORT_OSS.PRIVATE_TERMS_ENV_VAR)
            os.environ[EXPORT_OSS.PRIVATE_TERMS_ENV_VAR] = str(deny)
            try:
                _, v_clean = EXPORT_OSS.scan_content(root, ["clean.txt"])
                self.assertEqual(v_clean, [])
                _, v_bad = EXPORT_OSS.scan_content(
                    root, ["bad_udid.txt", "bad_email.txt", "bad_custom.txt"]
                )
            finally:
                if prev is None:
                    os.environ.pop(EXPORT_OSS.PRIVATE_TERMS_ENV_VAR, None)
                else:
                    os.environ[EXPORT_OSS.PRIVATE_TERMS_ENV_VAR] = prev

            self.assertTrue(any("[CONTENT_PRIVACY_UDID]" in v for v in v_bad), v_bad)
            self.assertTrue(any("[CONTENT_PRIVACY_LOCAL_EMAIL]" in v for v in v_bad), v_bad)
            self.assertTrue(any("[CONTENT_PRIVACY_GUARD]" in v for v in v_bad), v_bad)

    def test_private_terms_file_unset_or_blank_returns_empty(self) -> None:
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop(EXPORT_OSS.PRIVATE_TERMS_ENV_VAR, None)
            self.assertEqual(EXPORT_OSS.load_private_terms_patterns(), [])
        with mock.patch.dict(os.environ, {EXPORT_OSS.PRIVATE_TERMS_ENV_VAR: "   "}, clear=False):
            self.assertEqual(EXPORT_OSS.load_private_terms_patterns(), [])

    def test_private_terms_file_missing_or_directory_fails_visibly(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "clean.txt").write_text("hello\n", encoding="utf-8")
            missing_path = str(root / "does_not_exist_denylist.txt")

            for bad_path in (missing_path, str(root)):
                with mock.patch.dict(
                    os.environ, {EXPORT_OSS.PRIVATE_TERMS_ENV_VAR: bad_path}, clear=False
                ):
                    with self.assertRaises(RuntimeError) as ctx:
                        EXPORT_OSS.load_private_terms_patterns()
                    self.assertIn("[PRIVATE_TERMS_CONFIG]", str(ctx.exception))
                    self.assertIn(EXPORT_OSS.PRIVATE_TERMS_ENV_VAR, str(ctx.exception))

                    scanned, violations = EXPORT_OSS.scan_content(root, ["clean.txt"])
                    self.assertEqual(scanned, 0)
                    self.assertEqual(len(violations), 1)
                    self.assertIn("[PRIVATE_TERMS_CONFIG]", violations[0])

    def test_private_terms_file_unreadable_fails_without_leaking_contents(self) -> None:
        secret_sentinel = "TOP_SECRET_DENYLIST_SENTINEL_9911"
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "clean.txt").write_text("hello\n", encoding="utf-8")
            deny = root / "unreadable_deny.txt"
            deny.write_text(secret_sentinel + "\n", encoding="utf-8")

            with mock.patch.dict(
                os.environ, {EXPORT_OSS.PRIVATE_TERMS_ENV_VAR: str(deny)}, clear=False
            ):
                with mock.patch.object(
                    Path, "read_text", side_effect=PermissionError(13, "Permission denied")
                ):
                    with self.assertRaises(RuntimeError) as ctx:
                        EXPORT_OSS.load_private_terms_patterns()
                    err_msg = str(ctx.exception)
                    self.assertIn("[PRIVATE_TERMS_CONFIG]", err_msg)
                    self.assertIn("Permission denied", err_msg)
                    self.assertNotIn(secret_sentinel, err_msg)

                    scanned, violations = EXPORT_OSS.scan_content(root, ["clean.txt"])
                    self.assertEqual(scanned, 0)
                    self.assertEqual(len(violations), 1)
                    self.assertIn("[PRIVATE_TERMS_CONFIG]", violations[0])
                    self.assertNotIn(secret_sentinel, violations[0])

    def test_whitelist_includes_bilingual_readme_and_binary_png_assets(self) -> None:
        self.assertIn("README.zh-CN.md", EXPORT_OSS.WHITELIST_FILES)
        self.assertIn("oss/assets/hero.png", EXPORT_OSS.WHITELIST_FILES)
        self.assertIn("oss/assets/showcase.png", EXPORT_OSS.WHITELIST_FILES)

        png_bytes = (
            b"\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR\x00\x00\x00\x01"
            b"\x00\x00\x00\x01\x08\x06\x00\x00\x00\x1f\x15\xc4\x89"
        )
        with tempfile.TemporaryDirectory() as td:
            root = Path(td) / "repo"
            out_dir = Path(td) / "out"
            assets = root / "oss/assets"
            assets.mkdir(parents=True, exist_ok=True)
            (root / "README.zh-CN.md").write_text("# BotFlow\n", encoding="utf-8")
            (assets / "hero.png").write_bytes(png_bytes)
            (assets / "showcase.png").write_bytes(png_bytes)

            self.assertFalse(EXPORT_OSS.is_text_candidate(assets / "hero.png"))
            self.assertFalse(EXPORT_OSS.is_text_candidate(assets / "showcase.png"))
            self.assertTrue(EXPORT_OSS.is_text_candidate(root / "README.zh-CN.md"))

            rel_files = ["README.zh-CN.md", "oss/assets/hero.png", "oss/assets/showcase.png"]
            scanned, violations = EXPORT_OSS.scan_content(root, rel_files)
            self.assertEqual(scanned, 1)
            self.assertEqual(violations, [])

            EXPORT_OSS.copy_export(root, out_dir, rel_files, [])
            exported_count, verified_scanned, out_violations = EXPORT_OSS.verify_export_tree(out_dir)
            self.assertEqual(exported_count, 3)
            self.assertEqual(verified_scanned, 1)
            self.assertEqual(out_violations, [])
            self.assertEqual((out_dir / "oss/assets/hero.png").read_bytes(), png_bytes)
            self.assertEqual((out_dir / "oss/assets/showcase.png").read_bytes(), png_bytes)


if __name__ == "__main__":
    unittest.main()
