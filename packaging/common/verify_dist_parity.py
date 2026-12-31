#!/usr/bin/env python3
"""BotFlow TC-MOVE-04 Recursive dist/** & Canonical Mobile Shim Parity Verifier.

Compares a compiled shared UI build directory (`packages/ui/dist`) recursively
against an embedded target directory inside a packaged app bundle:
  - Desktop (`resources/app/ui` or `BotFlow.app/Contents/Resources/app/ui`)
  - Mobile (`Payload/BotFlowTablet.app/desktop_ui`, `assets/desktop_ui`,
    `resources/rawfile/desktop_ui`)

Also optionally verifies canonical `clients/mobile_shells/bridge/bf_mobile_host_shim.js`
byte-for-byte SHA-256 parity inside the target directory, and supports `--self-test`
to validate positive and negative (mismatch/missing/extra) detection cleanly.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import sys
import tempfile
from pathlib import Path


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def collect_recursive_hashes(root: Path) -> dict[str, str]:
    root = root.resolve()
    result: dict[str, str] = {}
    for fp in sorted(root.rglob("*")):
        if fp.is_file():
            rel = fp.relative_to(root).as_posix()
            result[rel] = sha256_file(fp)
    return result


def verify_dist_parity(
    ui_dist: Path,
    target_dir: Path,
    shim_path: Path | None = None,
    shim_rel: str = "bf_mobile_host_shim.js",
    allow_extra_files: set[str] | None = None,
    strict_no_extra: bool = False,
) -> dict[str, object]:
    ui_dist = ui_dist.resolve()
    target_dir = target_dir.resolve()
    errors: list[str] = []

    if not ui_dist.is_dir():
        errors.append(f"ui_dist directory not found: {ui_dist}")
    if not target_dir.is_dir():
        errors.append(f"target_dir directory not found: {target_dir}")
    if errors:
        return {
            "ok": False,
            "ui_dist_file_count": 0,
            "matched_count": 0,
            "missing": [],
            "mismatched": [],
            "unexpected_extra": [],
            "shim_ok": shim_path is None,
            "errors": errors,
        }

    src_hashes = collect_recursive_hashes(ui_dist)
    dst_hashes = collect_recursive_hashes(target_dir)

    if "index.html" not in src_hashes:
        errors.append(f"ui_dist missing index.html: {ui_dist}")

    missing: list[str] = []
    mismatched: list[dict[str, str]] = []
    matched = 0

    for rel, expected_sha in src_hashes.items():
        actual_sha = dst_hashes.get(rel)
        if actual_sha is None:
            missing.append(rel)
        elif actual_sha != expected_sha:
            mismatched.append({"path": rel, "expected": expected_sha, "actual": actual_sha})
        else:
            matched += 1

    shim_ok = True
    shim_expected = ""
    shim_actual = ""
    allowed_extras = set(allow_extra_files or set())
    if shim_path is not None:
        shim_path = shim_path.resolve()
        allowed_extras.add(shim_rel)
        if not shim_path.is_file():
            shim_ok = False
            errors.append(f"canonical shim not found: {shim_path}")
        else:
            shim_expected = sha256_file(shim_path)
            shim_actual = dst_hashes.get(shim_rel, "")
            if shim_actual != shim_expected:
                shim_ok = False
                errors.append(
                    f"shim SHA-256 mismatch for '{shim_rel}': expected={shim_expected} actual={shim_actual or '<missing>'}"
                )

    extra_files = sorted(k for k in dst_hashes if k not in src_hashes and k not in allowed_extras)
    unexpected_extra = extra_files if strict_no_extra else []
    if unexpected_extra:
        errors.append(f"unexpected extra files in target_dir: {unexpected_extra[:10]}")

    ok = (
        len(errors) == 0
        and len(missing) == 0
        and len(mismatched) == 0
        and shim_ok
        and len(src_hashes) > 0
    )

    return {
        "ok": ok,
        "ui_dist": str(ui_dist),
        "target_dir": str(target_dir),
        "ui_dist_file_count": len(src_hashes),
        "matched_count": matched,
        "index_html_sha256": src_hashes.get("index.html", ""),
        "missing": missing,
        "mismatched": mismatched,
        "extra_files": extra_files,
        "unexpected_extra": unexpected_extra,
        "shim_ok": shim_ok,
        "shim_sha256": shim_expected if shim_path is not None else None,
        "errors": errors,
        "files": src_hashes,
    }


def run_self_test() -> int:
    with tempfile.TemporaryDirectory(prefix="bf_verify_dist_parity_") as tmp:
        root = Path(tmp)
        src = root / "ui_dist"
        dst = root / "target_ui"
        (src / "assets").mkdir(parents=True)
        (dst / "assets").mkdir(parents=True)
        shim = root / "bf_mobile_host_shim.js"

        (src / "index.html").write_text("<!doctype html><title>BotFlow</title>\n", encoding="utf-8")
        (src / "assets" / "app.js").write_text("console.log('ok');\n", encoding="utf-8")
        shim.write_text("window.bfHost = { isControlOnly: true };\n", encoding="utf-8")

        (dst / "index.html").write_bytes((src / "index.html").read_bytes())
        (dst / "assets" / "app.js").write_bytes((src / "assets" / "app.js").read_bytes())
        (dst / "bf_mobile_host_shim.js").write_bytes(shim.read_bytes())

        # 1. Exact match + shim PASS
        res_ok = verify_dist_parity(src, dst, shim_path=shim, strict_no_extra=True)
        assert res_ok["ok"] is True, f"expected PASS: {res_ok}"
        assert res_ok["matched_count"] == 2 and res_ok["shim_ok"] is True

        # 2. Tampered asset -> FAIL
        (dst / "assets" / "app.js").write_text("console.log('tampered');\n", encoding="utf-8")
        res_tamper = verify_dist_parity(src, dst, shim_path=shim, strict_no_extra=True)
        assert res_tamper["ok"] is False and len(res_tamper["mismatched"]) == 1

        # 3. Restore asset, tamper shim -> FAIL
        (dst / "assets" / "app.js").write_bytes((src / "assets" / "app.js").read_bytes())
        (dst / "bf_mobile_host_shim.js").write_text("tampered\n", encoding="utf-8")
        res_shim = verify_dist_parity(src, dst, shim_path=shim, strict_no_extra=True)
        assert res_shim["ok"] is False and res_shim["shim_ok"] is False

        # 4. Restore shim, add unexpected extra file with strict_no_extra -> FAIL
        (dst / "bf_mobile_host_shim.js").write_bytes(shim.read_bytes())
        (dst / "assets" / "stale.js").write_text("stale\n", encoding="utf-8")
        res_extra = verify_dist_parity(src, dst, shim_path=shim, strict_no_extra=True)
        assert res_extra["ok"] is False and res_extra["unexpected_extra"] == ["assets/stale.js"]

        # 5. Missing file -> FAIL
        (dst / "assets" / "stale.js").unlink()
        (dst / "assets" / "app.js").unlink()
        res_missing = verify_dist_parity(src, dst, shim_path=shim, strict_no_extra=True)
        assert res_missing["ok"] is False and res_missing["missing"] == ["assets/app.js"]

    print("[verify_dist_parity] SELF-TEST PASS (5/5 positive + negative tamper/shim/extra/missing assertions)")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify recursive packages/ui/dist/** & canonical mobile shim SHA-256 parity.")
    parser.add_argument("--ui-dist", type=Path, help="Path to compiled packages/ui/dist")
    parser.add_argument("--target-dir", type=Path, help="Path to embedded ui/ or desktop_ui/ directory")
    parser.add_argument("--shim", type=Path, default=None, help="Optional canonical bf_mobile_host_shim.js path")
    parser.add_argument("--shim-rel", default="bf_mobile_host_shim.js", help="Relative path of shim inside target-dir")
    parser.add_argument("--allow-extra", action="append", default=[], help="Allowed extra relative file in target-dir (repeatable)")
    parser.add_argument("--strict-no-extra", action="store_true", help="Fail if target-dir contains files absent from ui-dist (excluding shim/allow-extra)")
    parser.add_argument("--write-manifest", type=Path, default=None, help="Optional output path for sorted SHA-256 JSON manifest")
    parser.add_argument("--json", action="store_true", help="Emit JSON report to stdout")
    parser.add_argument("--self-test", action="store_true", help="Run built-in 5-case positive/negative self-test")
    args = parser.parse_args()

    if args.self_test:
        return run_self_test()

    if not args.ui_dist or not args.target_dir:
        parser.error("--ui-dist and --target-dir are required unless --self-test is set")

    report = verify_dist_parity(
        ui_dist=args.ui_dist,
        target_dir=args.target_dir,
        shim_path=args.shim,
        shim_rel=args.shim_rel,
        allow_extra_files=set(args.allow_extra),
        strict_no_extra=args.strict_no_extra,
    )

    if args.write_manifest is not None:
        args.write_manifest.parent.mkdir(parents=True, exist_ok=True)
        args.write_manifest.write_text(
            json.dumps(
                {
                    "ok": report["ok"],
                    "ui_dist_file_count": report["ui_dist_file_count"],
                    "index_html_sha256": report["index_html_sha256"],
                    "shim_sha256": report["shim_sha256"],
                    "files": report["files"],
                },
                indent=2,
                sort_keys=True,
            )
            + "\n",
            encoding="utf-8",
        )

    summary = {k: v for k, v in report.items() if k != "files"}
    if args.json:
        print(json.dumps(summary, indent=2, sort_keys=True))
    else:
        status = "PASS" if report["ok"] else "FAIL"
        shim_sha = report.get("shim_sha256")
        shim_part = f" shim={str(shim_sha)[:12]}" if shim_sha else ""
        print(
            f"[verify_dist_parity] {status}: matched={report.get('matched_count', 0)}/{report.get('ui_dist_file_count', 0)} "
            f"index={str(report.get('index_html_sha256', ''))[:12]}{shim_part} "
            f"missing={len(report.get('missing', []))} mismatched={len(report.get('mismatched', []))} "
            f"extra={len(report.get('unexpected_extra', []))}"
        )
        for err in report.get("errors", []):
            print(f"[verify_dist_parity] ERROR: {err}", file=sys.stderr)

    return 0 if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
