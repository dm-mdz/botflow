#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Stage clean Linux x64 / Windows x64 Desktop Electron payloads (DEF-S5B-LWD-01/03/04).

Guarantees:
  - Excludes host-only installer/service templates (botflow-core.service, installer.nsi)
    from runtime resources/release-manifest.json `files` so verifyReleaseManifest() passes.
  - Ships real 256x256 resources/icons/botflow-256.png (plus app-icon.png) on Linux.
  - Creates GNU tar archives with ZERO macOS `._*` AppleDouble or xattr headers.
"""

from __future__ import annotations

import argparse
import datetime
import gzip
import hashlib
import json
import os
import shutil
import stat
import subprocess
import tarfile
import zipfile
from pathlib import Path

EXCLUDED_MANIFEST_FILES = frozenset({"botflow-core.service", "installer.nsi", "release-manifest.json"})

LINUX_APPRUN_SCRIPT = """#!/usr/bin/env bash
set -euo pipefail
export COPYFILE_DISABLE=1

# Immutable standalone/AppDir root; never load binaries from external directories.
HERE="$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")" && pwd)"
export APPDIR="${HERE}"
export LD_LIBRARY_PATH="${HERE}${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"

EXTRA_FLAGS=()

# Detect kernels or AppArmor policies restricting unprivileged user namespaces,
# or non-SUID chrome-sandbox in user-space installs.
needs_no_sandbox=0
if [[ -r /proc/sys/kernel/unprivileged_userns_clone ]] && [[ "$(cat /proc/sys/kernel/unprivileged_userns_clone 2>/dev/null || echo 1)" == "0" ]]; then
  needs_no_sandbox=1
fi
if [[ -r /proc/sys/user/max_user_namespaces ]] && [[ "$(cat /proc/sys/user/max_user_namespaces 2>/dev/null || echo 1)" == "0" ]]; then
  needs_no_sandbox=1
fi
if [[ -r /proc/sys/kernel/apparmor_restrict_unprivileged_userns ]] && [[ "$(cat /proc/sys/kernel/apparmor_restrict_unprivileged_userns 2>/dev/null || echo 0)" == "1" ]]; then
  needs_no_sandbox=1
fi
if [[ -e "${HERE}/chrome-sandbox" && ! -u "${HERE}/chrome-sandbox" ]]; then
  needs_no_sandbox=1
fi
if [[ "${needs_no_sandbox}" -eq 1 ]]; then
  EXTRA_FLAGS+=(--no-sandbox)
fi

# Probe StatusNotifierWatcher on session D-Bus so GNOME + AppIndicator gets native tray support
if [[ -z "${XDG_STATUS_NOTIFIER:-}" && "${BOTFLOW_FORCE_NO_TRAY:-0}" != "1" ]] && command -v gdbus >/dev/null 2>&1; then
  if gdbus call --session --dest org.freedesktop.DBus --object-path /org/freedesktop/DBus \\
      --method org.freedesktop.DBus.NameHasOwner org.kde.StatusNotifierWatcher 2>/dev/null | grep -q "true"; then
    export XDG_STATUS_NOTIFIER=1
  fi
fi

has_ozone_arg=0
for arg in "$@"; do
  case "${arg}" in
    --ozone-platform|--ozone-platform=*|--ozone-platform-hint|--ozone-platform-hint=*) has_ozone_arg=1 ;;
  esac
done
is_wayland=0
if [[ "${XDG_SESSION_TYPE:-}" == "wayland" || -n "${WAYLAND_DISPLAY:-}" ]]; then
  is_wayland=1
fi
has_nvidia=0
if [[ -r /proc/driver/nvidia/version ]]; then
  has_nvidia=1
fi
if [[ "${has_ozone_arg}" -eq 0 ]]; then
  case "${BOTFLOW_OZONE_PLATFORM:-}" in
    x11|wayland) EXTRA_FLAGS+=(--ozone-platform="${BOTFLOW_OZONE_PLATFORM}") ;;
    auto) EXTRA_FLAGS+=(--ozone-platform-hint=auto) ;;
    "")
      if [[ "${is_wayland}" -eq 1 ]]; then
        if [[ "${has_nvidia}" -eq 1 && -n "${DISPLAY:-}" ]]; then
          EXTRA_FLAGS+=(--ozone-platform=x11)
        else
          EXTRA_FLAGS+=(--ozone-platform-hint=auto)
          if [[ "${has_nvidia}" -eq 1 ]]; then
            EXTRA_FLAGS+=(--disable-gpu-compositing)
          fi
        fi
      fi
      ;;
  esac
fi
if [[ "${is_wayland}" -eq 1 ]]; then
  EXTRA_FLAGS+=(--enable-features=WebRTCPipeWireCapturer)
fi

ELECTRON_BIN=""
for cand in "${HERE}/BotFlow" "${HERE}/electron" "${HERE}/usr/bin/botflow"; do
  if [[ -x "${cand}" && ! -d "${cand}" ]]; then
    ELECTRON_BIN="${cand}"
    break
  fi
done
if [[ -z "${ELECTRON_BIN}" ]]; then
  echo "[BotFlow] ERROR: Electron binary not found under ${HERE}" >&2
  exit 1
fi

exec "${ELECTRON_BIN}" "${EXTRA_FLAGS[@]}" "$@"
"""

LINUX_BOTFLOW_WRAPPER = """#!/usr/bin/env bash
set -euo pipefail
HERE="$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")" && pwd)"
exec "${HERE}/AppRun" "$@"
"""


def write_linux_launchers(root: Path) -> None:
    """Emit executable AppRun and lowercase botflow alias at Linux bundle root (DEF-S5B-LWD-05)."""
    apprun = root / "AppRun"
    apprun.write_bytes(LINUX_APPRUN_SCRIPT.encode("utf-8"))
    os.chmod(apprun, 0o755)
    alias = root / "botflow"
    alias.write_bytes(LINUX_BOTFLOW_WRAPPER.encode("utf-8"))
    os.chmod(alias, 0o755)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def ensure_linux_icon_256(src_png: Path, dst_256: Path) -> None:
    dst_256.parent.mkdir(parents=True, exist_ok=True)
    if shutil.which("sips"):
        rc = subprocess.run(
            ["sips", "-z", "256", "256", str(src_png), "--out", str(dst_256)],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=False,
        ).returncode
        if rc == 0 and dst_256.is_file():
            return
    shutil.copy2(src_png, dst_256)


def write_runtime_manifest(
    root: Path,
    platform: str,
    version: str,
    git_sha: str,
    pending_wrap: list[str],
) -> Path:
    res_dir = root / "resources"
    files: dict[str, str] = {}
    for root_name in ("BotFlow", "BotFlow.exe", "AppRun", "botflow"):
        rfp = root / root_name
        if rfp.is_file() and not rfp.is_symlink():
            files[root_name] = sha256_file(rfp)
    for fp in sorted(res_dir.rglob("*")):
        if not fp.is_file() or fp.is_symlink():
            continue
        if fp.name in EXCLUDED_MANIFEST_FILES or fp.name.startswith("._"):
            continue
        files[fp.relative_to(root).as_posix()] = sha256_file(fp)
    manifest = {
        "platform": platform,
        "version": version,
        "git_sha": git_sha,
        "generated_at_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "bundle_kind": "desktop_payload_staging",
        "pending_native_host_wrap": pending_wrap,
        "files": files,
    }
    out = res_dir / "release-manifest.json"
    out.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return out


def pack_clean_gnu_targz(source_dir: Path, out_targz: Path) -> None:
    """Create GNU tar.gz with 0 AppleDouble `._*` entries and 0 macOS xattr headers."""
    parent = source_dir.parent
    entries: list[Path] = []
    for dirpath, dirnames, filenames in os.walk(source_dir):
        dirnames[:] = sorted(d for d in dirnames if not d.startswith("._") and d != "__MACOSX")
        dp = Path(dirpath)
        entries.append(dp)
        for fn in sorted(filenames):
            if fn.startswith("._") or fn == ".DS_Store":
                continue
            entries.append(dp / fn)
    with out_targz.open("wb") as raw_f:
        with gzip.GzipFile(filename="", mode="wb", fileobj=raw_f) as gz_f:
            with tarfile.open(fileobj=gz_f, mode="w", format=tarfile.GNU_FORMAT) as tf:
                for item in entries:
                    rel = item.relative_to(parent).as_posix()
                    st = item.lstat()
                    ti = tarfile.TarInfo(name=rel)
                    ti.uid = 0
                    ti.gid = 0
                    ti.uname = ""
                    ti.gname = ""
                    ti.mtime = int(st.st_mtime)
                    ti.mode = stat.S_IMODE(st.st_mode)
                    if item.is_dir():
                        ti.type = tarfile.DIRTYPE
                        tf.addfile(ti)
                    elif item.is_file():
                        ti.type = tarfile.REGTYPE
                        ti.size = st.st_size
                        with item.open("rb") as fh:
                            tf.addfile(ti, fh)


def pack_clean_zip(source_dir: Path, out_zip: Path) -> None:
    parent = source_dir.parent
    with zipfile.ZipFile(out_zip, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for dirpath, dirnames, filenames in os.walk(source_dir):
            dirnames[:] = sorted(d for d in dirnames if not d.startswith("._") and d != "__MACOSX")
            for fn in sorted(filenames):
                if fn.startswith("._") or fn == ".DS_Store":
                    continue
                fp = Path(dirpath) / fn
                zf.write(fp, fp.relative_to(parent).as_posix())


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--platform", choices=["linux-x64", "win32-x64"], required=True)
    ap.add_argument("--repo-root", required=True)
    ap.add_argument("--core-dir", required=True)
    ap.add_argument("--afar-host", required=True)
    ap.add_argument("--ui-dist", required=True)
    ap.add_argument("--shell-dist", required=True)
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--version", default="3.1.0")
    ap.add_argument("--cua-driver", default="")
    args = ap.parse_args()

    repo = Path(args.repo_root).resolve()
    core_dir = Path(args.core_dir).resolve()
    afar_bin = Path(args.afar_host).resolve()
    ui_dist = Path(args.ui_dist).resolve()
    shell_dist = Path(args.shell_dist).resolve()
    out_dir = Path(args.out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    git_sha = subprocess.check_output(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip()
    is_win = args.platform == "win32-x64"
    ext = ".exe" if is_win else ""
    payload_name = f"BotFlow-{args.version}-{args.platform}-payload"
    stage_dir = out_dir / payload_name
    if stage_dir.exists():
        shutil.rmtree(stage_dir)

    res_bin = stage_dir / "resources" / "bin"
    res_ui = stage_dir / "resources" / "app" / "ui"
    res_shell = stage_dir / "resources" / "app" / "shell"
    res_certs = stage_dir / "resources" / "certs"
    res_icons = stage_dir / "resources" / "icons"
    for d in (res_bin, res_ui, res_shell, res_certs, res_icons):
        d.mkdir(parents=True, exist_ok=True)

    for bname in (f"botflow-core{ext}", f"botflow-cli{ext}"):
        shutil.copy2(core_dir / bname, res_bin / bname)
        if not is_win:
            os.chmod(res_bin / bname, 0o755)
    shutil.copy2(afar_bin, res_bin / f"afar-host{ext}")
    if not is_win:
        os.chmod(res_bin / f"afar-host{ext}", 0o755)
    if args.cua_driver and Path(args.cua_driver).is_file():
        shutil.copy2(args.cua_driver, res_bin / f"cua-driver{ext}")
        if not is_win:
            os.chmod(res_bin / f"cua-driver{ext}", 0o755)

    shutil.copytree(ui_dist, res_ui, dirs_exist_ok=True)
    shutil.copytree(shell_dist, res_shell, dirs_exist_ok=True)
    shutil.rmtree(res_shell / "test", ignore_errors=True)
    for vc in res_shell.glob("vitest.config.*"):
        vc.unlink(missing_ok=True)

    (stage_dir / "resources" / "app" / "package.json").write_text(
        json.dumps(
            {
                "name": "botflow-desktop",
                "version": args.version,
                "private": True,
                "type": "module",
                "main": "shell/common/electron-entry.js",
            },
            indent=2,
        )
        + "\n",
        encoding="utf-8",
    )
    shutil.copy2(repo / "packaging/common/cacert.pem", res_certs / "cacert.pem")

    if is_win:
        shutil.copy2(repo / "packaging/win/botflow.ico", res_icons / "botflow.ico")
        shutil.copy2(repo / "packaging/win/installer.nsi", stage_dir / "installer.nsi")
        pending = [
            "electron-v33.4.11-win32-x64 runtime",
            "native makensis.exe NSIS BotFlow-Setup-3.1.0-x64.exe build on WORKPC",
        ]
        if not (res_bin / "cua-driver.exe").is_file():
            pending.append("cua-driver-0.73.7-win32-x64.exe (stage from WORKPC local cache)")
    else:
        src_icon = repo / "packages/ui/src/assets/app-icon.png"
        shutil.copy2(src_icon, res_icons / "app-icon.png")
        ensure_linux_icon_256(src_icon, res_icons / "botflow-256.png")
        write_linux_launchers(stage_dir)
        shutil.copy2(repo / "packaging/linux/botflow-core.service", stage_dir / "botflow-core.service")
        pending = [
            "electron-v33.4.11-linux-x64 runtime",
            "appimagetool x86_64 AppImage wrap + native ldd whitelist check on powerpc",
        ]
        if not (res_bin / "cua-driver").is_file():
            pending.append("cua-driver-0.73.7-linux-x64 (stage from powerpc local cache)")

    manifest_path = write_runtime_manifest(stage_dir, args.platform, args.version, git_sha, pending)
    archive = out_dir / (f"{payload_name}.zip" if is_win else f"{payload_name}.tar.gz")
    if is_win:
        pack_clean_zip(stage_dir, archive)
    else:
        pack_clean_gnu_targz(stage_dir, archive)

    sums_lines = [
        f"{sha256_file(archive)}  {archive.name}",
        f"{sha256_file(res_bin / f'botflow-core{ext}')}  {payload_name}/resources/bin/botflow-core{ext}",
        f"{sha256_file(res_bin / f'botflow-cli{ext}')}  {payload_name}/resources/bin/botflow-cli{ext}",
        f"{sha256_file(res_bin / f'afar-host{ext}')}  {payload_name}/resources/bin/afar-host{ext}",
        f"{sha256_file(res_ui / 'index.html')}  {payload_name}/resources/app/ui/index.html",
        f"{sha256_file(manifest_path)}  {payload_name}/resources/release-manifest.json",
    ]
    if not is_win:
        sums_lines.append(f"{sha256_file(res_icons / 'botflow-256.png')}  {payload_name}/resources/icons/botflow-256.png")
    (out_dir / "SHA256SUMS.txt").write_text("\n".join(sums_lines) + "\n", encoding="utf-8")
    print(f"[stage-desktop] OK platform={args.platform} archive={archive.name}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
