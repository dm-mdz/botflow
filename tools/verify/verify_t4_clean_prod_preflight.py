#!/usr/bin/env python3
"""Train 4 T4-M03b (R1-3): Platform-Split Clean Production Layout & Cold-Start Preflight Verifier.

Enforces zero dev-fallback/hot-swap and exact platform-split production packaging layouts:
  - macOS (unpacked `.app` or readonly-mounted `.dmg`):
      BotFlow.app/Contents/Resources/app/{package.json, shell/common/electron-entry.js,
      shell/common/preload-entry.cjs, ui/index.html} + Resources/certs/cacert.pem +
      Resources/release-manifest.json + default_app.asar ABSENT + 0 shell/test & vitest.config*
      (manifest.spec.json:31-49 & build_mac.sh:185,247,798-805).
  - Windows Track A (unpacked dir containing `resources/app.asar`):
      resources/app.asar containing those 4 entries & 0 shell/test & 0 vitest.config* +
      resources/certs/cacert.pem + resources/icons/botflow.ico + resources/release-manifest.json
      (manifest.spec.json:44-47 & build_win.ps1:805-808).
  - Mobile iOS / Android:
      embedded desktop_ui/** + canonical bf_mobile_host_shim.js (mobileSixBridges 8/8) +
      release-manifest.json (when present) + AUD-15 == 0 (zero 5665 / tool.cu.lease.release).
  - Non-intrusive cold-start core-RPC-200 verification (isolated headless `botflow-core` on
    ephemeral loopback port & temp data-dir; NEVER touches :41688/:41689 or user desktop GUI).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import secrets
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
import zipfile
from pathlib import Path
from typing import Any


DEV_FALLBACK_ENV_VARS = (
    "BOTFLOW_DEV_UI_URL",
    "VITE_DEV_SERVER_URL",
    "BOTFLOW_HOT_SWAP",
    "ELECTRON_RENDERER_URL",
)
REQUIRED_APP_ENTRIES = (
    "package.json",
    "shell/common/electron-entry.js",
    "shell/common/preload-entry.cjs",
    "ui/index.html",
)
AUD15_RE = re.compile(r"tool\.cu\.lease\.release|\b5665\b")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def check_clean_env(env: dict[str, str] | None = None) -> dict[str, Any]:
    src = env if env is not None else dict(os.environ)
    active = {k: src[k] for k in DEV_FALLBACK_ENV_VARS if str(src.get(k) or "").strip()}
    return {
        "ok": len(active) == 0,
        "forbidden_dev_env": active,
    }


def _scan_symlinks_under(root_dir: Path) -> list[str]:
    hits: list[str] = []
    if not root_dir.is_dir():
        return hits
    for p in root_dir.rglob("*"):
        if p.is_symlink():
            hits.append(str(p.relative_to(root_dir)))
    return hits


def _validate_desktop_pkg_json(raw: bytes) -> list[str]:
    errors: list[str] = []
    try:
        pkg = json.loads(raw.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        return [f"invalid package.json: {exc}"]
    if pkg.get("name") != "botflow-desktop":
        errors.append(f"package.json name mismatch: {pkg.get('name')!r}")
    if "productName" in pkg and pkg.get("productName") != "BotFlow":
        errors.append(f"package.json productName mismatch: {pkg.get('productName')!r}")
    if pkg.get("type") != "module":
        errors.append(f"package.json type mismatch: {pkg.get('type')!r}")
    if pkg.get("main") != "shell/common/electron-entry.js":
        errors.append(f"package.json main mismatch: {pkg.get('main')!r}")
    return errors


def check_macos_app_layout(app_dir: Path) -> dict[str, Any]:
    """Validate macOS unpacked BotFlow.app layout (manifest.spec.json:31-49 & build_mac.sh:185,247,798-805)."""
    errors: list[str] = []
    res_dir = app_dir / "Contents/Resources"
    app_res = res_dir / "app"
    if not app_dir.is_dir():
        return {"ok": False, "platform": "macos", "errors": [f"BotFlow.app missing: {app_dir}"]}

    for rel in REQUIRED_APP_ENTRIES:
        p = app_res / rel
        if not p.is_file() or p.stat().st_size == 0:
            errors.append(f"macOS missing required unpacked entry: Contents/Resources/app/{rel}")

    pkg_path = app_res / "package.json"
    if pkg_path.is_file():
        errors.extend(_validate_desktop_pkg_json(pkg_path.read_bytes()))

    cacert = res_dir / "certs/cacert.pem"
    if not cacert.is_file() or cacert.stat().st_size == 0:
        errors.append("macOS missing Contents/Resources/certs/cacert.pem")

    manifest = res_dir / "release-manifest.json"
    if not manifest.is_file():
        errors.append("macOS missing Contents/Resources/release-manifest.json")
    else:
        try:
            json.loads(manifest.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            errors.append(f"macOS invalid release-manifest.json: {exc}")

    if (res_dir / "default_app.asar").exists():
        errors.append("macOS forbidden default_app.asar present")
    if (res_dir / "ui").exists() or (res_dir / "shell").exists():
        errors.append("macOS legacy Resources/ui or Resources/shell residual present")
    if (app_res / "shell/test").exists():
        errors.append("macOS forbidden app/shell/test directory present")
    shell_dir = app_res / "shell"
    if shell_dir.is_dir():
        for child in shell_dir.iterdir():
            if child.name.startswith("vitest.config"):
                errors.append(f"macOS forbidden app/shell/{child.name} present")

    symlinks = _scan_symlinks_under(app_res)
    if symlinks:
        errors.append(f"macOS forbidden symlinks inside Resources/app: {symlinks[:5]}")

    return {
        "ok": len(errors) == 0,
        "platform": "macos",
        "layout": "unpacked_resources_app",
        "app_dir": str(app_dir),
        "errors": errors,
    }


def check_macos_dmg_layout(dmg_path: Path) -> dict[str, Any]:
    if not dmg_path.is_file():
        return {"ok": False, "platform": "macos_dmg", "errors": [f"DMG missing: {dmg_path}"]}
    mount_point = Path(tempfile.mkdtemp(prefix="bf_t4_preflight_dmg_"))
    attached = False
    try:
        proc = subprocess.run(
            ["hdiutil", "attach", "-nobrowse", "-readonly", "-mountpoint", str(mount_point), str(dmg_path)],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=60,
        )
        if proc.returncode != 0:
            return {"ok": False, "platform": "macos_dmg", "errors": [f"hdiutil attach failed: {proc.stdout.strip()}"]}
        attached = True
        res = check_macos_app_layout(mount_point / "BotFlow.app")
        res["dmg_path"] = str(dmg_path)
        return res
    finally:
        if attached:
            subprocess.run(["hdiutil", "detach", str(mount_point), "-force"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=30)
        shutil.rmtree(mount_point, ignore_errors=True)


def read_asar_header_and_lookup(asar_path: Path) -> tuple[dict[str, Any], int]:
    with asar_path.open("rb") as f:
        raw = f.read(16)
        if len(raw) < 16:
            raise ValueError("app.asar header truncated (<16 bytes)")
        _, header_size, _, json_size = struct.unpack("<IIII", raw)
        header_bytes = f.read(json_size)
        if len(header_bytes) != json_size:
            raise ValueError("app.asar JSON header truncated")
        header = json.loads(header_bytes.decode("utf-8"))
        return header, 8 + header_size


def _asar_lookup(header: dict[str, Any], rel: str) -> dict[str, Any] | None:
    node: Any = header
    for part in rel.split("/"):
        files = node.get("files") if isinstance(node, dict) else None
        if not isinstance(files, dict) or part not in files:
            return None
        node = files[part]
    return node if isinstance(node, dict) else None


def check_windows_track_a_layout(win_dir: Path) -> dict[str, Any]:
    """Validate Windows Track A resources/app.asar layout (manifest.spec.json:44-47 & build_win.ps1:805-808)."""
    errors: list[str] = []
    res_dir = win_dir / "resources"
    asar_path = res_dir / "app.asar"
    if not asar_path.is_file():
        errors.append(f"Windows missing required resources/app.asar at {asar_path}")
    else:
        try:
            header, data_offset = read_asar_header_and_lookup(asar_path)
            for req in REQUIRED_APP_ENTRIES:
                entry = _asar_lookup(header, req)
                if not isinstance(entry, dict) or int(entry.get("size") or 0) <= 0:
                    errors.append(f"Windows app.asar missing required entry: {req}")
            if _asar_lookup(header, "shell/test") is not None:
                errors.append("Windows app.asar contains forbidden shell/test")
            shell_node = _asar_lookup(header, "shell") or {}
            for name in (shell_node.get("files") or {}).keys():
                if name.startswith("vitest.config"):
                    errors.append(f"Windows app.asar contains forbidden shell/{name}")
            pkg_entry = _asar_lookup(header, "package.json")
            if isinstance(pkg_entry, dict) and "offset" in pkg_entry and "size" in pkg_entry:
                with asar_path.open("rb") as f:
                    f.seek(data_offset + int(pkg_entry["offset"]))
                    errors.extend(_validate_desktop_pkg_json(f.read(int(pkg_entry["size"]))))
        except (OSError, ValueError, KeyError, json.JSONDecodeError) as exc:
            errors.append(f"Windows app.asar parse failure: {exc}")

    if not (res_dir / "certs/cacert.pem").is_file():
        errors.append("Windows missing resources/certs/cacert.pem")
    if not (res_dir / "icons/botflow.ico").is_file():
        errors.append("Windows missing resources/icons/botflow.ico")
    manifest = res_dir / "release-manifest.json"
    if not manifest.is_file():
        errors.append("Windows missing resources/release-manifest.json")
    else:
        try:
            json.loads(manifest.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            errors.append(f"Windows invalid release-manifest.json: {exc}")

    return {
        "ok": len(errors) == 0,
        "platform": "windows_track_a",
        "layout": "packed_resources_app_asar",
        "win_dir": str(win_dir),
        "errors": errors,
    }


def check_mobile_bundle_preflight(
    platform_name: str,
    desktop_ui_dir: Path | None = None,
    apk_path: Path | None = None,
    manifest_path: Path | None = None,
) -> dict[str, Any]:
    errors: list[str] = []
    aud15_hits: list[str] = []
    shim_text = ""

    if apk_path is not None:
        if not apk_path.is_file():
            return {"ok": False, "platform": platform_name, "errors": [f"APK missing: {apk_path}"]}
        with zipfile.ZipFile(apk_path, "r") as zf:
            names = set(zf.namelist())
            if "assets/desktop_ui/index.html" not in names:
                errors.append(f"{platform_name} APK missing assets/desktop_ui/index.html")
            if "assets/desktop_ui/bf_mobile_host_shim.js" not in names:
                errors.append(f"{platform_name} APK missing assets/desktop_ui/bf_mobile_host_shim.js")
            else:
                shim_text = zf.read("assets/desktop_ui/bf_mobile_host_shim.js").decode("utf-8", errors="replace")
            for n in sorted(names):
                if n.endswith((".xml", ".json", ".properties", ".html")):
                    body = zf.read(n).decode("utf-8", errors="replace")
                    if AUD15_RE.search(body):
                        aud15_hits.append(n)
    elif desktop_ui_dir is not None:
        if not (desktop_ui_dir / "index.html").is_file():
            errors.append(f"{platform_name} missing desktop_ui/index.html")
        shim_p = desktop_ui_dir / "bf_mobile_host_shim.js"
        if not shim_p.is_file():
            errors.append(f"{platform_name} missing desktop_ui/bf_mobile_host_shim.js")
        else:
            shim_text = shim_p.read_text(encoding="utf-8", errors="replace")
        symlinks = _scan_symlinks_under(desktop_ui_dir)
        if symlinks:
            errors.append(f"{platform_name} forbidden symlinks in desktop_ui: {symlinks[:5]}")
        for f in sorted(desktop_ui_dir.rglob("*")):
            if f.is_file() and f.suffix in (".html", ".json", ".xml", ".plist"):
                if AUD15_RE.search(f.read_text(encoding="utf-8", errors="replace")):
                    aud15_hits.append(str(f.relative_to(desktop_ui_dir)))
    else:
        errors.append(f"{platform_name} neither desktop_ui_dir nor apk_path provided")

    if shim_text:
        for req_tok in (
            "control_only_rpc_forbidden",
            "mobileSixBridges",
            "scanQr",
            "pickAndUploadMedia",
            "shareSystem",
            "notifyLocal",
            "getNetworkType",
            "onLifecycleState",
            "onNotificationTap",
        ):
            if req_tok not in shim_text:
                errors.append(f"{platform_name} shim missing canonical token {req_tok}")
    if aud15_hits:
        errors.append(f"{platform_name} AUD-15 violation (5665/tool.cu.lease.release) in: {aud15_hits[:5]}")
    if manifest_path is not None and not manifest_path.is_file():
        errors.append(f"{platform_name} missing release-manifest.json: {manifest_path}")

    return {
        "ok": len(errors) == 0,
        "platform": platform_name,
        "aud15_hits": aud15_hits,
        "errors": errors,
    }


def _pick_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def verify_cold_start_core_rpc_200(core_bin: Path) -> dict[str, Any]:
    """Non-intrusive headless cold-start core-RPC-200 verification (0 GUI takeover, 0 :41688/:41689 touch)."""
    if not core_bin.is_file():
        return {"ok": False, "error": f"core_bin missing: {core_bin}"}
    ws_port = _pick_free_port()
    http_port = _pick_free_port()
    token = secrets.token_hex(16)
    with tempfile.TemporaryDirectory(prefix="bf_t4_preflight_core_") as td:
        tmp = Path(td)
        data_dir = tmp / "data"
        data_dir.mkdir(parents=True, exist_ok=True)
        ipc_sock = tmp / "bf.sock"
        log_path = tmp / "core.log"
        env = dict(os.environ)
        env["BOTFLOW_T4_PREFLIGHT_TOK"] = token
        log_f = log_path.open("w", encoding="utf-8")
        proc = subprocess.Popen(
            [
                str(core_bin),
                "--headless",
                "--no-boot-probe",
                "--data-dir",
                str(data_dir),
                "--host",
                "127.0.0.1",
                "--port",
                str(ws_port),
                "--http-port",
                str(http_port),
                "--ipc",
                str(ipc_sock),
                "--auth-token-env",
                "BOTFLOW_T4_PREFLIGHT_TOK",
            ],
            stdout=log_f,
            stderr=subprocess.STDOUT,
            env=env,
        )
        try:
            base_url = f"http://127.0.0.1:{http_port}/rpc"
            unauth_status = 0
            auth_status = 0
            auth_ok = False
            deadline = time.time() + 15.0
            body = json.dumps({"method": "chat.snapshot", "params": {}}).encode("utf-8")
            while time.time() < deadline:
                try:
                    req = urllib.request.Request(
                        base_url,
                        data=body,
                        headers={"Content-Type": "application/json", "Authorization": f"Bearer {token}"},
                        method="POST",
                    )
                    with urllib.request.urlopen(req, timeout=2.0) as resp:
                        auth_status = resp.status
                        parsed = json.loads(resp.read().decode("utf-8"))
                        auth_ok = auth_status == 200 and isinstance(parsed, dict) and ("result" in parsed or "ok" in parsed)
                        break
                except (urllib.error.URLError, OSError, json.JSONDecodeError):
                    time.sleep(0.15)
            # Negative unauthenticated check must reject with 401
            try:
                req_u = urllib.request.Request(base_url, data=body, headers={"Content-Type": "application/json"}, method="POST")
                with urllib.request.urlopen(req_u, timeout=2.0) as resp_u:
                    unauth_status = resp_u.status
            except urllib.error.HTTPError as exc:
                unauth_status = exc.code
            except (urllib.error.URLError, OSError):
                unauth_status = 0
        finally:
            proc.terminate()
            try:
                exit_code = proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                exit_code = proc.wait(timeout=5)
            log_f.close()
        core_log = log_path.read_text(encoding="utf-8", errors="replace")
        leaked_zero = "leaked_bytes=0" in core_log or "leaked" not in core_log.lower()
        return {
            "ok": auth_ok and unauth_status == 401 and exit_code == 0,
            "http_auth_status": auth_status,
            "http_unauth_status": unauth_status,
            "core_exit_code": exit_code,
            "leaked_bytes_zero": leaked_zero,
            "core_sha256": sha256_file(core_bin),
        }


def _build_synthetic_asar(dest: Path, entries: dict[str, bytes]) -> None:
    """Build a valid Electron ASAR binary archive for self-testing Windows Track A verification."""
    root_files: dict[str, Any] = {}
    blobs = bytearray()
    for rel, data in sorted(entries.items()):
        parts = rel.split("/")
        cur = root_files
        for folder in parts[:-1]:
            cur = cur.setdefault(folder, {"files": {}})["files"]
        cur[parts[-1]] = {"size": len(data), "offset": str(len(blobs))}
        blobs.extend(data)
    header_json = json.dumps({"files": root_files}, separators=(",", ":")).encode("utf-8")
    pad = (4 - (len(header_json) % 4)) % 4
    header_padded = header_json + (b"\x00" * pad)
    header_size = 8 + len(header_padded)
    pickle_size = 4 + len(header_padded)
    prefix = struct.pack("<IIII", 4, header_size, pickle_size, len(header_json))
    dest.parent.mkdir(parents=True, exist_ok=True)
    dest.write_bytes(prefix + header_padded + bytes(blobs))


def run_self_test() -> int:
    valid_pkg = json.dumps({
        "name": "botflow-desktop",
        "productName": "BotFlow",
        "type": "module",
        "main": "shell/common/electron-entry.js",
    }).encode("utf-8")
    valid_shim = (
        "window.botflow={mobileSixBridges:{scanQr(){},pickAndUploadMedia(){},shareSystem(){},"
        "notifyLocal(){},getNetworkType(){},onLifecycleState(){},onNotificationTap(){}}};"
    ).encode("utf-8")

    with tempfile.TemporaryDirectory(prefix="bf_t4_preflight_selftest_") as td:
        base = Path(td)
        # 1. Clean env positive & dev-fallback negative
        assert check_clean_env({"PATH": "/usr/bin"})["ok"] is True
        assert check_clean_env({"BOTFLOW_DEV_UI_URL": "http://127.0.0.1:5173"})["ok"] is False

        # 2. macOS valid unpacked layout + 3 negatives (missing entry, default_app.asar, shell/test)
        mac_app = base / "BotFlow.app"
        res = mac_app / "Contents/Resources"
        (res / "app/shell/common").mkdir(parents=True, exist_ok=True)
        (res / "app/ui").mkdir(parents=True, exist_ok=True)
        (res / "certs").mkdir(parents=True, exist_ok=True)
        (res / "app/package.json").write_bytes(valid_pkg)
        (res / "app/shell/common/electron-entry.js").write_text("export {};", encoding="utf-8")
        (res / "app/shell/common/preload-entry.cjs").write_text("module.exports = {};", encoding="utf-8")
        (res / "app/ui/index.html").write_text("<!doctype html>", encoding="utf-8")
        (res / "certs/cacert.pem").write_text("CERT", encoding="utf-8")
        (res / "release-manifest.json").write_text("{}", encoding="utf-8")
        assert check_macos_app_layout(mac_app)["ok"] is True

        (res / "app/shell/common/preload-entry.cjs").unlink()
        assert check_macos_app_layout(mac_app)["ok"] is False, "macOS missing preload-entry.cjs MUST fail"
        (res / "app/shell/common/preload-entry.cjs").write_text("module.exports = {};", encoding="utf-8")

        (res / "default_app.asar").write_bytes(b"stub")
        assert check_macos_app_layout(mac_app)["ok"] is False, "macOS default_app.asar MUST fail"
        (res / "default_app.asar").unlink()

        (res / "app/shell/test").mkdir(parents=True, exist_ok=True)
        assert check_macos_app_layout(mac_app)["ok"] is False, "macOS shell/test MUST fail"
        (res / "app/shell/test").rmdir()

        # 3. Windows Track A valid resources/app.asar + 3 negatives (missing entry, shell/test, missing ico)
        win_dir = base / "win_prod"
        win_entries = {
            "package.json": valid_pkg,
            "shell/common/electron-entry.js": b"export {};",
            "shell/common/preload-entry.cjs": b"module.exports = {};",
            "ui/index.html": b"<!doctype html>",
        }
        _build_synthetic_asar(win_dir / "resources/app.asar", win_entries)
        (win_dir / "resources/certs").mkdir(parents=True, exist_ok=True)
        (win_dir / "resources/icons").mkdir(parents=True, exist_ok=True)
        (win_dir / "resources/certs/cacert.pem").write_text("CERT", encoding="utf-8")
        (win_dir / "resources/icons/botflow.ico").write_bytes(b"\x00\x00\x01\x00")
        (win_dir / "resources/release-manifest.json").write_text("{}", encoding="utf-8")
        assert check_windows_track_a_layout(win_dir)["ok"] is True

        bad_win_entries = {k: v for k, v in win_entries.items() if k != "shell/common/electron-entry.js"}
        _build_synthetic_asar(win_dir / "resources/app.asar", bad_win_entries)
        assert check_windows_track_a_layout(win_dir)["ok"] is False, "Windows missing electron-entry.js in app.asar MUST fail"

        test_win_entries = dict(win_entries, **{"shell/test/a.test.js": b"test"})
        _build_synthetic_asar(win_dir / "resources/app.asar", test_win_entries)
        assert check_windows_track_a_layout(win_dir)["ok"] is False, "Windows shell/test in app.asar MUST fail"

        _build_synthetic_asar(win_dir / "resources/app.asar", win_entries)
        (win_dir / "resources/icons/botflow.ico").unlink()
        assert check_windows_track_a_layout(win_dir)["ok"] is False, "Windows missing botflow.ico MUST fail"

        # 4. Mobile iOS/Android positive + missing shim negative + AUD-15 negative
        mob_dir = base / "ios_desktop_ui"
        mob_dir.mkdir(parents=True, exist_ok=True)
        (mob_dir / "index.html").write_text("<!doctype html>", encoding="utf-8")
        (mob_dir / "bf_mobile_host_shim.js").write_bytes(valid_shim + b"\n// control_only_rpc_forbidden\n")
        assert check_mobile_bundle_preflight("ios", desktop_ui_dir=mob_dir)["ok"] is True

        (mob_dir / "bf_mobile_host_shim.js").unlink()
        assert check_mobile_bundle_preflight("ios", desktop_ui_dir=mob_dir)["ok"] is False, "Mobile missing shim MUST fail"
        (mob_dir / "bf_mobile_host_shim.js").write_bytes(valid_shim + b"\n// control_only_rpc_forbidden\n")
        (mob_dir / "index.html").write_text("<!doctype html><!-- tool.cu.lease.release -->", encoding="utf-8")
        assert check_mobile_bundle_preflight("ios", desktop_ui_dir=mob_dir)["ok"] is False, "Mobile AUD-15 leak MUST fail"

    print("[verify_t4_clean_prod_preflight] SELF-TEST PASS (env + macOS unpacked + Win Track A app.asar + mobile AUD-15 10/10)")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Train 4 T4-M03b Platform-Split Clean Production Preflight Verifier")
    parser.add_argument("--mac-app", default="", help="Unpacked macOS BotFlow.app path")
    parser.add_argument("--mac-dmg", default="", help="Signed macOS .dmg path (readonly mount)")
    parser.add_argument("--win-dir", default="", help="Windows Track A unpacked install/staging dir")
    parser.add_argument("--ios-app", default="", help="iOS BotFlowTablet.app bundle path")
    parser.add_argument("--android-apk", default="", help="Android APK path")
    parser.add_argument("--android-stage", default="", help="Android staging dir")
    parser.add_argument("--core-bin", default="", help="Optional non-RC botflow-core for headless cold-start RPC-200 check")
    parser.add_argument("--json", action="store_true", help="Print JSON report")
    parser.add_argument("--json-out", default="", help="Write JSON report to path")
    parser.add_argument("--self-test", action="store_true", help="Run built-in positive/negative self-tests")
    args = parser.parse_args()

    if args.self_test:
        return run_self_test()

    checks: dict[str, Any] = {"clean_env": check_clean_env()}
    if args.mac_app:
        checks["macos_app"] = check_macos_app_layout(Path(args.mac_app).resolve())
    if args.mac_dmg:
        checks["macos_dmg"] = check_macos_dmg_layout(Path(args.mac_dmg).resolve())
    if args.win_dir:
        checks["windows_track_a"] = check_windows_track_a_layout(Path(args.win_dir).resolve())
    if args.ios_app:
        ios_app = Path(args.ios_app).resolve()
        checks["ios_mobile"] = check_mobile_bundle_preflight(
            "ios",
            desktop_ui_dir=ios_app / "desktop_ui",
            manifest_path=(ios_app / "release-manifest.json") if (ios_app / "release-manifest.json").exists() else None,
        )
    if args.android_apk:
        checks["android_apk"] = check_mobile_bundle_preflight("android", apk_path=Path(args.android_apk).resolve())
    elif args.android_stage:
        st = Path(args.android_stage).resolve()
        checks["android_stage"] = check_mobile_bundle_preflight(
            "android",
            desktop_ui_dir=st / "assets/desktop_ui",
            manifest_path=(st / "assets/release-manifest.json") if (st / "assets/release-manifest.json").exists() else None,
        )
    if args.core_bin:
        checks["cold_start_core_rpc_200"] = verify_cold_start_core_rpc_200(Path(args.core_bin).resolve())

    overall_ok = all(bool(v.get("ok")) for v in checks.values())
    report = {
        "schema_version": 1,
        "gate": "T4-M03b_clean_prod_preflight",
        "ok": overall_ok,
        "checks": checks,
    }
    payload = json.dumps(report, indent=2, ensure_ascii=False)
    if args.json_out:
        out_p = Path(args.json_out).resolve()
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(payload + "\n", encoding="utf-8")
    if args.json:
        print(payload)
    else:
        print(f"[verify_t4_clean_prod_preflight] {'PASS' if overall_ok else 'FAIL'} checks={list(checks.keys())}")
    return 0 if overall_ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
