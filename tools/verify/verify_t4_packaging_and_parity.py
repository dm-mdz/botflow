#!/usr/bin/env python3
"""Train 4 T4-M03 (R1-2): 6-Platform Recursive Dist/Shim Parity, Signing & Authenticode Verifier.

Verifies:
  1. 100% recursive `packages/ui/dist/**` SHA-256 parity across built targets + canonical
     `clients/mobile_shells/bridge/bf_mobile_host_shim.js` SHA-256 parity across 3 mobile shells
     (plus empty-dist negative fail-closed check).
  2. Formal signing receipt validation:
     - macOS / iOS `codesign --verify --deep --strict` + approved Apple TeamIdentifier receipt.
     - Android `apksigner verify --print-certs` receipt & embedded APK `assets/desktop_ui/**` parity.
     - Windows G:145 Authenticode receipt validation (`Get-AuthenticodeSignature` JSON receipt
       binding `Status == "Valid"`, approved signer, and exact installer SHA-256; missing receipt
       -> `BLOCKED_WIN_UNSIGNED_INSTALLER`, invalid -> `FAIL`, Mac-only -> `BLOCKED_HOST_ENV`).
  3. Honest host/platform disclosures for unavailable targets:
     - HarmonyOS NEXT -> `BLOCKED_OHOS_UNSIGNED_HAP` (`huawei_physical: UNVERIFIED_PHYSICAL`).
     - Linux -> `BLOCKED_HOST_ENV` (when absent on macOS host).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import re
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
if str(REPO_ROOT / "packaging/common") not in sys.path:
    sys.path.insert(0, str(REPO_ROOT / "packaging/common"))

from verify_dist_parity import sha256_file, verify_dist_parity


DEFAULT_APPLE_TEAM_ENV = "BOTFLOW_APPLE_TEAM_ID"
DEFAULT_WIN_SIGNERS = ("botflow",)
BOSS_R4_SETTLED_REF = "S1226-164513-mrzdeMac-Mini_local"


def run_cmd(cmd: list[str], cwd: Path | None = None, timeout: int = 90) -> tuple[int, str]:
    proc = subprocess.run(
        cmd,
        cwd=str(cwd) if cwd else None,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        timeout=timeout,
    )
    return proc.returncode, proc.stdout


def parse_codesign_receipt(output: str, expected_team_id: str | None = None) -> dict[str, Any]:
    team_match = re.search(r"^TeamIdentifier=(.+)$", output, flags=re.MULTILINE)
    auth_matches = re.findall(r"^Authority=(.+)$", output, flags=re.MULTILINE)
    sig_match = re.search(r"^Signature=(.+)$", output, flags=re.MULTILINE)
    team_id = team_match.group(1).strip() if team_match else ""
    sig_kind = sig_match.group(1).strip() if sig_match else ""
    is_adhoc = sig_kind.lower() == "adhoc" or team_id.lower() in ("", "not set")
    team_ok = True if not expected_team_id else (team_id == expected_team_id)
    ok = (not is_adhoc) and bool(auth_matches) and team_ok
    return {
        "ok": ok,
        "team_id": team_id,
        "authorities": auth_matches,
        "is_adhoc": is_adhoc,
        "expected_team_id": expected_team_id or "",
        "team_match": team_ok,
    }


def parse_apksigner_receipt(output: str) -> dict[str, Any]:
    verified = "Verifies" in output or "Verified using" in output
    sha256_m = re.search(r"certificate SHA-256 digest:\s*([0-9a-fA-F]{64})", output)
    dn_m = re.search(r"certificate DN:\s*(.+)", output)
    return {
        "ok": verified and bool(sha256_m),
        "verified": verified,
        "cert_sha256": sha256_m.group(1).lower() if sha256_m else "",
        "cert_dn": dn_m.group(1).strip() if dn_m else "",
    }


def validate_win_authenticode_receipt(
    installer_path: Path | None,
    receipt_path: Path | None,
    approved_signers: tuple[str, ...] = DEFAULT_WIN_SIGNERS,
    host_os: str | None = None,
) -> dict[str, Any]:
    """Validate Windows G:145 Get-AuthenticodeSignature receipt against installer SHA-256."""
    cur_os = (host_os or platform.system()).lower()
    if installer_path is None and receipt_path is None:
        if cur_os != "windows":
            return {
                "ok": False,
                "status": "BLOCKED_HOST_ENV",
                "reason": "Windows installer & Authenticode receipt absent on non-Windows host",
                "g145_enforced": True,
            }
        return {
            "ok": False,
            "status": "BLOCKED_WIN_UNSIGNED_INSTALLER",
            "reason": "Windows installer or Authenticode receipt not provided",
            "g145_enforced": True,
        }

    if installer_path is None or not installer_path.is_file():
        return {
            "ok": False,
            "status": "FAIL",
            "reason": f"Windows installer file missing: {installer_path}",
            "g145_enforced": True,
        }

    actual_sha = sha256_file(installer_path)
    if receipt_path is None or not receipt_path.is_file():
        return {
            "ok": False,
            "status": "BLOCKED_WIN_UNSIGNED_INSTALLER",
            "installer_sha256": actual_sha,
            "reason": "Missing Get-AuthenticodeSignature receipt JSON; unsigned Windows installer blocked per G:145",
            "g145_enforced": True,
        }

    try:
        receipt = json.loads(receipt_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        return {
            "ok": False,
            "status": "FAIL",
            "installer_sha256": actual_sha,
            "reason": f"Malformed Authenticode receipt JSON: {exc}",
            "g145_enforced": True,
        }

    sig_status = str(receipt.get("Status") or receipt.get("status") or "").strip()
    receipt_sha = str(receipt.get("InstallerSha256") or receipt.get("installer_sha256") or "").strip().lower()
    signer_subject = str(
        receipt.get("SignerSubject")
        or receipt.get("signer_subject")
        or ((receipt.get("SignerCertificate") or {}).get("Subject") if isinstance(receipt.get("SignerCertificate"), dict) else "")
        or ""
    ).strip()
    signer_thumb = str(
        receipt.get("SignerThumbprint")
        or receipt.get("signer_thumbprint")
        or ((receipt.get("SignerCertificate") or {}).get("Thumbprint") if isinstance(receipt.get("SignerCertificate"), dict) else "")
        or ""
    ).strip()

    if sig_status.lower() in ("notsigned", "unsigned", ""):
        return {
            "ok": False,
            "status": "BLOCKED_WIN_UNSIGNED_INSTALLER",
            "authenticode_status": sig_status or "NotSigned",
            "installer_sha256": actual_sha,
            "reason": "Installer has no Authenticode signature (Status=NotSigned); blocked per G:145",
            "g145_enforced": True,
        }

    errors: list[str] = []
    if sig_status != "Valid":
        errors.append(f"Get-AuthenticodeSignature Status={sig_status!r} != 'Valid'")
    if not receipt_sha or receipt_sha != actual_sha:
        errors.append(f"Installer SHA-256 mismatch (receipt={receipt_sha!r} vs actual={actual_sha!r})")
    approved_match = any(tok.lower() in signer_subject.lower() for tok in approved_signers if tok)
    if not signer_subject or not approved_match:
        errors.append(f"Unapproved or empty Authenticode signer subject: {signer_subject!r}")
    if not signer_thumb:
        errors.append("Missing SignerThumbprint in Authenticode receipt")

    if errors:
        return {
            "ok": False,
            "status": "FAIL",
            "authenticode_status": sig_status,
            "installer_sha256": actual_sha,
            "receipt_sha256": receipt_sha,
            "signer_subject": signer_subject,
            "signer_thumbprint": signer_thumb,
            "errors": errors,
            "g145_enforced": True,
        }

    return {
        "ok": True,
        "status": "PASS",
        "authenticode_status": sig_status,
        "installer_sha256": actual_sha,
        "signer_subject": signer_subject,
        "signer_thumbprint": signer_thumb,
        "g145_enforced": True,
    }


def verify_apk_embedded_parity(
    ui_dist: Path,
    shim_path: Path,
    apk_path: Path,
) -> dict[str, Any]:
    if not apk_path.is_file():
        return {"ok": False, "error": f"APK missing: {apk_path}"}
    with tempfile.TemporaryDirectory(prefix="bf_t4_apk_parity_") as td:
        extract_dir = Path(td) / "desktop_ui"
        extract_dir.mkdir(parents=True, exist_ok=True)
        prefix = "assets/desktop_ui/"
        extracted = 0
        with zipfile.ZipFile(apk_path, "r") as zf:
            for member in zf.namelist():
                if not member.startswith(prefix) or member.endswith("/"):
                    continue
                rel = member[len(prefix):]
                if rel.startswith("/") or ".." in Path(rel).parts:
                    return {"ok": False, "error": f"Unsafe zip member path: {member}"}
                dest = extract_dir / rel
                dest.parent.mkdir(parents=True, exist_ok=True)
                dest.write_bytes(zf.read(member))
                extracted += 1
        if extracted == 0:
            return {"ok": False, "error": "APK contains 0 assets/desktop_ui/** entries"}
        report = verify_dist_parity(
            ui_dist,
            extract_dir,
            shim_path=shim_path,
            shim_rel="bf_mobile_host_shim.js",
            strict_no_extra=True,
        )
        report["apk_sha256"] = sha256_file(apk_path)
        return report


def check_empty_dist_negative(ui_dist: Path, shim_path: Path) -> dict[str, Any]:
    with tempfile.TemporaryDirectory(prefix="bf_t4_empty_dist_") as td:
        empty_dir = Path(td) / "empty_dist"
        empty_dir.mkdir(parents=True, exist_ok=True)
        res = verify_dist_parity(
            ui_dist,
            empty_dir,
            shim_path=shim_path,
            shim_rel="bf_mobile_host_shim.js",
            strict_no_extra=True,
        )
        failed_closed = not bool(res.get("ok"))
        return {
            "ok": failed_closed,
            "negative_failed_closed": failed_closed,
            "errors": res.get("errors", []),
        }


def verify_mac_target(
    ui_dist: Path,
    mac_app: Path,
    expected_team_id: str | None,
    require_formal_sign: bool,
) -> dict[str, Any]:
    ui_dir = mac_app / "Contents/Resources/app/ui"
    parity = verify_dist_parity(ui_dist, ui_dir, shim_path=None, strict_no_extra=True)
    rc_v, out_v = run_cmd(["codesign", "--verify", "--deep", "--strict", str(mac_app)])
    rc_d, out_d = run_cmd(["codesign", "-dvv", str(mac_app)])
    sign_receipt = parse_codesign_receipt(out_d, expected_team_id=expected_team_id)
    sign_ok = (rc_v == 0 and rc_d == 0) and (sign_receipt["ok"] if require_formal_sign else True)
    return {
        "ok": bool(parity.get("ok")) and sign_ok,
        "status": "PASS" if (bool(parity.get("ok")) and sign_ok) else "FAIL",
        "shim_status": "N/A_BY_DESIGN_DESKTOP",
        "dist_parity": parity,
        "codesign_verify_rc": rc_v,
        "codesign_receipt": sign_receipt,
        "require_formal_sign": require_formal_sign,
    }


def verify_ios_target(
    ui_dist: Path,
    shim_path: Path,
    ios_app: Path,
    expected_team_id: str | None,
    require_formal_sign: bool,
) -> dict[str, Any]:
    ui_dir = ios_app / "desktop_ui"
    parity = verify_dist_parity(
        ui_dist,
        ui_dir,
        shim_path=shim_path,
        shim_rel="bf_mobile_host_shim.js",
        allow_extra_files={"bf_tablet_host_shim.js", "poc_step0.html"},
        strict_no_extra=True,
    )
    rc_v, _ = run_cmd(["codesign", "--verify", "--deep", "--strict", str(ios_app)])
    rc_d, out_d = run_cmd(["codesign", "-dvv", str(ios_app)])
    sign_receipt = parse_codesign_receipt(out_d, expected_team_id=expected_team_id)
    sign_ok = (rc_v == 0 and rc_d == 0) and (sign_receipt["ok"] if require_formal_sign else True)
    return {
        "ok": bool(parity.get("ok")) and sign_ok,
        "status": "PASS" if (bool(parity.get("ok")) and sign_ok) else "FAIL",
        "dist_parity": parity,
        "codesign_verify_rc": rc_v,
        "codesign_receipt": sign_receipt,
        "require_formal_sign": require_formal_sign,
    }


def verify_android_target(
    ui_dist: Path,
    shim_path: Path,
    apk_path: Path | None,
    stage_dir: Path | None,
    apksigner_bin: str | None,
    require_formal_sign: bool,
) -> dict[str, Any]:
    if apk_path is not None:
        parity = verify_apk_embedded_parity(ui_dist, shim_path, apk_path)
        sig_receipt: dict[str, Any] = {"ok": False, "skipped": True}
        if apksigner_bin and Path(apksigner_bin).is_file():
            rc_s, out_s = run_cmd([apksigner_bin, "verify", "--print-certs", str(apk_path)])
            sig_receipt = parse_apksigner_receipt(out_s)
            sig_receipt["rc"] = rc_s
        sign_ok = (sig_receipt.get("ok") is True) if require_formal_sign else True
        return {
            "ok": bool(parity.get("ok")) and sign_ok,
            "status": "PASS" if (bool(parity.get("ok")) and sign_ok) else "FAIL",
            "dist_parity": parity,
            "apksigner_receipt": sig_receipt,
            "require_formal_sign": require_formal_sign,
        }
    if stage_dir is not None:
        parity = verify_dist_parity(
            ui_dist,
            stage_dir / "assets/desktop_ui",
            shim_path=shim_path,
            shim_rel="bf_mobile_host_shim.js",
            strict_no_extra=True,
        )
        return {
            "ok": bool(parity.get("ok")),
            "status": "PASS" if bool(parity.get("ok")) else "FAIL",
            "dist_parity": parity,
            "apksigner_receipt": {"ok": False, "skipped": True, "reason": "stage_only_no_apk"},
        }
    return {"ok": False, "status": "BLOCKED_NOT_PROVIDED"}


def run_self_test() -> int:
    with tempfile.TemporaryDirectory(prefix="bf_t4_pkg_selftest_") as td:
        base = Path(td)
        ui_dist = base / "dist"
        (ui_dist / "assets").mkdir(parents=True, exist_ok=True)
        (ui_dist / "index.html").write_text("<!doctype html><title>BotFlow</title>", encoding="utf-8")
        (ui_dist / "assets/app.js").write_text("console.log('t4');", encoding="utf-8")
        shim = base / "bf_mobile_host_shim.js"
        shim.write_text("window.botflow = { mobileSixBridges: {} };", encoding="utf-8")

        # 1. Parity positive + empty-dist negative + tamper negative
        target_ok = base / "mobile_desktop_ui"
        (target_ok / "assets").mkdir(parents=True, exist_ok=True)
        (target_ok / "index.html").write_text((ui_dist / "index.html").read_text(encoding="utf-8"), encoding="utf-8")
        (target_ok / "assets/app.js").write_text((ui_dist / "assets/app.js").read_text(encoding="utf-8"), encoding="utf-8")
        (target_ok / "bf_mobile_host_shim.js").write_text(shim.read_text(encoding="utf-8"), encoding="utf-8")
        p_ok = verify_dist_parity(ui_dist, target_ok, shim_path=shim, strict_no_extra=True)
        assert p_ok["ok"] is True, f"positive parity failed: {p_ok}"

        empty_neg = check_empty_dist_negative(ui_dist, shim)
        assert empty_neg["ok"] is True, f"empty-dist negative did not fail closed: {empty_neg}"

        (target_ok / "bf_mobile_host_shim.js").write_text("tampered", encoding="utf-8")
        p_tamper = verify_dist_parity(ui_dist, target_ok, shim_path=shim, strict_no_extra=True)
        assert p_tamper["ok"] is False, "tampered shim must fail"

        # 2. APK embedded zip parity positive & negative
        apk = base / "BotFlow.apk"
        with zipfile.ZipFile(apk, "w") as zf:
            zf.writestr("assets/desktop_ui/index.html", (ui_dist / "index.html").read_bytes())
            zf.writestr("assets/desktop_ui/assets/app.js", (ui_dist / "assets/app.js").read_bytes())
            zf.writestr("assets/desktop_ui/bf_mobile_host_shim.js", shim.read_bytes())
        apk_ok = verify_apk_embedded_parity(ui_dist, shim, apk)
        assert apk_ok["ok"] is True, f"APK parity failed: {apk_ok}"

        # 3. Codesign & apksigner receipt parsers (positive + negative)
        cs_good = parse_codesign_receipt(
            "Authority=Developer ID Application: BotFlow Example (TEAMID1234)\nTeamIdentifier=TEAMID1234\n",
            expected_team_id="TEAMID1234",
        )
        assert cs_good["ok"] is True, cs_good
        cs_adhoc = parse_codesign_receipt("Signature=adhoc\nTeamIdentifier=not set\n", expected_team_id="TEAMID1234")
        assert cs_adhoc["ok"] is False and cs_adhoc["is_adhoc"] is True, cs_adhoc

        apks_good = parse_apksigner_receipt(
            f"Verifies\nSigner #1 certificate DN: CN=BotFlow\nSigner #1 certificate SHA-256 digest: {'a' * 64}\n"
        )
        assert apks_good["ok"] is True, apks_good
        apks_bad = parse_apksigner_receipt("DOES NOT VERIFY\n")
        assert apks_bad["ok"] is False, apks_bad

        # 4. Windows G:145 Authenticode validator (Mac-only, unsigned, invalid, sha mismatch, valid)
        win_mac_only = validate_win_authenticode_receipt(None, None, host_os="Darwin")
        assert win_mac_only["status"] == "BLOCKED_HOST_ENV", win_mac_only

        win_exe = base / "BotFlow-Setup.exe"
        win_exe.write_bytes(b"MZ" + b"\x00" * 1024)
        win_sha = sha256_file(win_exe)

        win_missing = validate_win_authenticode_receipt(win_exe, None, host_os="Windows")
        assert win_missing["status"] == "BLOCKED_WIN_UNSIGNED_INSTALLER", win_missing

        rec_unsigned = base / "rec_unsigned.json"
        rec_unsigned.write_text(json.dumps({"Status": "NotSigned", "InstallerSha256": win_sha}), encoding="utf-8")
        assert validate_win_authenticode_receipt(win_exe, rec_unsigned)["status"] == "BLOCKED_WIN_UNSIGNED_INSTALLER"

        rec_bad_sha = base / "rec_bad_sha.json"
        rec_bad_sha.write_text(
            json.dumps({
                "Status": "Valid",
                "InstallerSha256": "0" * 64,
                "SignerSubject": "CN=BotFlow Release",
                "SignerThumbprint": "ABCDEF123456",
            }),
            encoding="utf-8",
        )
        assert validate_win_authenticode_receipt(win_exe, rec_bad_sha)["status"] == "FAIL"

        rec_invalid = base / "rec_invalid.json"
        rec_invalid.write_text(
            json.dumps({
                "Status": "HashMismatch",
                "InstallerSha256": win_sha,
                "SignerSubject": "CN=BotFlow Release",
                "SignerThumbprint": "ABCDEF123456",
            }),
            encoding="utf-8",
        )
        assert validate_win_authenticode_receipt(win_exe, rec_invalid)["status"] == "FAIL"

        rec_valid = base / "rec_valid.json"
        rec_valid.write_text(
            json.dumps({
                "Status": "Valid",
                "InstallerSha256": win_sha,
                "SignerSubject": "CN=BotFlow Release, O=BotFlow",
                "SignerThumbprint": "ABCDEF123456",
            }),
            encoding="utf-8",
        )
        v_res = validate_win_authenticode_receipt(win_exe, rec_valid)
        assert v_res["ok"] is True and v_res["status"] == "PASS", v_res

    print("[verify_t4_packaging_and_parity] SELF-TEST PASS (parity + empty-dist + tamper + APK + codesign/apksigner + Win G:145 Authenticode 6/6)")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Train 4 T4-M03 6-Platform Packaging, Dist/Shim Parity & Authenticode Verifier")
    parser.add_argument("--root", default=".", help="Repository root")
    parser.add_argument("--ui-dist", default="", help="Path to packages/ui/dist")
    parser.add_argument("--shim", default="", help="Path to canonical bf_mobile_host_shim.js")
    parser.add_argument("--mac-app", default="", help="Built macOS BotFlow.app bundle path")
    parser.add_argument("--ios-app", default="", help="Built iOS BotFlowTablet.app bundle path")
    parser.add_argument("--android-apk", default="", help="Built Android APK path")
    parser.add_argument("--android-stage", default="", help="Android staging directory")
    parser.add_argument("--apksigner-bin", default=os.environ.get("BOTFLOW_APKSIGNER_BIN", ""), help="apksigner binary path")
    parser.add_argument("--win-installer", default="", help="Windows installer path")
    parser.add_argument("--win-authenticode-json", default="", help="Windows Get-AuthenticodeSignature JSON receipt")
    parser.add_argument("--ohos-hap", default="", help="Signed HarmonyOS NEXT HAP path")
    parser.add_argument("--linux-artifact", default="", help="Linux AppImage/deb artifact path")
    parser.add_argument("--apple-team-id", default=os.environ.get(DEFAULT_APPLE_TEAM_ENV, ""), help="Expected Apple Team ID")
    parser.add_argument(
        "--approved-win-signer",
        action="append",
        default=[],
        help="Approved Windows Authenticode signer substring (repeatable; defaults to BOTFLOW_WIN_SIGNERS/botflow)",
    )
    parser.add_argument("--require-formal-sign", action="store_true", help="Require non-adhoc formal signing receipts")
    parser.add_argument("--json", action="store_true", help="Print JSON report to stdout")
    parser.add_argument("--json-out", default="", help="Write JSON report to file")
    parser.add_argument("--self-test", action="store_true", help="Run built-in positive/negative self-tests")
    args = parser.parse_args()

    if args.self_test:
        return run_self_test()

    root = Path(args.root).resolve()
    ui_dist = Path(args.ui_dist).resolve() if args.ui_dist else (root / "packages/ui/dist")
    shim = Path(args.shim).resolve() if args.shim else (root / "clients/mobile_shells/bridge/bf_mobile_host_shim.js")

    platforms: dict[str, Any] = {}
    if args.mac_app:
        platforms["mac"] = verify_mac_target(ui_dist, Path(args.mac_app).resolve(), args.apple_team_id or None, args.require_formal_sign)
    else:
        platforms["mac"] = {"ok": False, "status": "NOT_SUPPLIED"}

    if args.ios_app:
        platforms["ios"] = verify_ios_target(ui_dist, shim, Path(args.ios_app).resolve(), args.apple_team_id or None, args.require_formal_sign)
    else:
        platforms["ios"] = {"ok": False, "status": "NOT_SUPPLIED"}

    if args.android_apk or args.android_stage:
        platforms["android"] = verify_android_target(
            ui_dist,
            shim,
            Path(args.android_apk).resolve() if args.android_apk else None,
            Path(args.android_stage).resolve() if args.android_stage else None,
            args.apksigner_bin or None,
            args.require_formal_sign,
        )
    else:
        platforms["android"] = {"ok": False, "status": "NOT_SUPPLIED"}

    env_win_signers = [s.strip() for s in os.environ.get("BOTFLOW_WIN_SIGNERS", "").split(",") if s.strip()]
    win_signers = tuple(args.approved_win_signer or env_win_signers or list(DEFAULT_WIN_SIGNERS))
    platforms["windows"] = validate_win_authenticode_receipt(
        Path(args.win_installer).resolve() if args.win_installer else None,
        Path(args.win_authenticode_json).resolve() if args.win_authenticode_json else None,
        approved_signers=win_signers,
    )
    platforms["harmonyos"] = (
        {"ok": False, "status": "BLOCKED_OHOS_UNSIGNED_HAP", "huawei_physical": "UNVERIFIED_PHYSICAL", "boss_ref": BOSS_R4_SETTLED_REF}
        if not args.ohos_hap
        else {"ok": False, "status": "BLOCKED_OHOS_UNSIGNED_HAP", "hap": args.ohos_hap, "huawei_physical": "UNVERIFIED_PHYSICAL"}
    )
    platforms["linux"] = (
        {"ok": False, "status": "BLOCKED_HOST_ENV", "reason": "Linux packaging not run on non-Linux host"}
        if not args.linux_artifact
        else {"ok": Path(args.linux_artifact).is_file(), "status": "PASS" if Path(args.linux_artifact).is_file() else "FAIL"}
    )

    empty_neg = check_empty_dist_negative(ui_dist, shim) if (ui_dist.is_dir() and shim.is_file()) else {"ok": False, "error": "missing ui_dist or shim"}
    failed_targets = [name for name, res in platforms.items() if res.get("status") == "FAIL"]
    blocked_targets = {name: res.get("status") for name, res in platforms.items() if str(res.get("status", "")).startswith("BLOCKED_")}

    report = {
        "schema_version": 1,
        "gate": "T4-M03_packaging_and_parity",
        "ui_dist_index_sha256": sha256_file(ui_dist / "index.html") if (ui_dist / "index.html").is_file() else "",
        "canonical_shim_sha256": sha256_file(shim) if shim.is_file() else "",
        "empty_dist_negative": empty_neg,
        "platforms": platforms,
        "failed_targets": failed_targets,
        "blocked_targets": blocked_targets,
        "ok": bool(empty_neg.get("ok")) and len(failed_targets) == 0,
    }
    payload = json.dumps(report, indent=2, ensure_ascii=False)
    if args.json_out:
        out_p = Path(args.json_out).resolve()
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(payload + "\n", encoding="utf-8")
    if args.json:
        print(payload)
    else:
        print(f"[verify_t4_packaging_and_parity] {'PASS' if report['ok'] else 'FAIL'} failed={failed_targets} blocked={blocked_targets}")
    return 0 if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
