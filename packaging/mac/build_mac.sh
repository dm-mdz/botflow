#!/usr/bin/env bash
set -euo pipefail

# BotFlow Phase 3 macOS arm64 Packager (Embedded Electron 33 + BF-261 Dual-Stage SHA-256 Gate).
#
# Pipeline:
#   1. Locate Electron.app runtime (arm64) & copy with ditto (preserving Framework symlinks), rename Electron -> BotFlow
#   2. Copy compiled arm64 botflow-core, botflow-cli & codex-acp
#   3. Copy UI dist + Shell dist into Resources/app/{ui,shell} with ESM package.json ("type":"module")
#   4. Install Info.plist (AtomApplication + privacy keys) + product icon (BotFlow.icns) + entitlements
#   5. Verify arm64 Mach-O via lipo -info on BotFlow, botflow-core, botflow-cli, codex-acp
#   6. Sign inside-out (Resources/bin/* + Frameworks/Helpers), compute release-manifest.json SHA-256, seal .app & codesign --verify --deep --strict
#   7. Build BotFlow-<ver>-arm64.dmg (hdiutil) and optional .zip, then verify mounted .dmg & .zip via BF-ARCH-14

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
CHECK_ARCH="${REPO_ROOT}/tools/check_arch.py"
INFO_PLIST_SRC="${SCRIPT_DIR}/Info.plist"
ENTITLEMENTS_SRC="${REPO_ROOT}/clients/desktop/shell/plat/mac/entitlements.mac.plist"
CACERT_SRC="${REPO_ROOT}/packaging/common/cacert.pem"

VERSION="3.0.0"
STAGE_DIR=""
OUT_DIR=""
CORE_BUILD_DIR="${REPO_ROOT}/build"
UI_DIST_DIR="${REPO_ROOT}/clients/desktop/ui/dist"
SHELL_DIST_DIR="${REPO_ROOT}/clients/desktop/shell/dist"
CORE_BUILD_DIR_EXPLICIT=0
UI_DIST_DIR_EXPLICIT=0
SHELL_DIST_DIR_EXPLICIT=0
SHELL_SRC_DIR="${REPO_ROOT}/clients/desktop/shell"
ELECTRON_APP_SRC="${BOTFLOW_ELECTRON_APP:-}"
ICON_ICNS_SRC="${BOTFLOW_MAC_ICON_ICNS:-}"
SIGN_IDENTITY="${BOTFLOW_MAC_SIGN_IDENTITY:-}"
FINGERPRINT_CACHE_DIR=""
FP_TOOL="${REPO_ROOT}/tools/layer_fingerprint.py"
CORE_CACHE_DIR=""
UI_CACHE_DIR=""
CORE_CACHE_HIT=0
UI_CACHE_HIT=0
SKIP_SIGN=0
BUILD_DMG=1
BUILD_ZIP=1
DMG_MOUNT_POINT=""
DMG_ATTACHED=0

abs_path() {
  python3 -c 'import os,sys; print(os.path.abspath(sys.argv[1]))' "$1"
}

cleanup_dmg_mount() {
  if [[ -n "${DMG_MOUNT_POINT}" ]]; then
    if [[ "${DMG_ATTACHED}" -eq 1 ]]; then
      hdiutil detach "${DMG_MOUNT_POINT}" -quiet >/dev/null 2>&1 \
        || hdiutil detach "${DMG_MOUNT_POINT}" -force -quiet >/dev/null 2>&1 \
        || true
      DMG_ATTACHED=0
    fi
    rmdir "${DMG_MOUNT_POINT}" >/dev/null 2>&1 || true
    DMG_MOUNT_POINT=""
  fi
}

trap cleanup_dmg_mount EXIT

usage() {
  cat <<'EOF'
Usage: build_mac.sh [options]
  --stage-dir <dir>        Staging directory for BotFlow.app
  --out-dir <dir>          Output directory for .dmg and .zip artifacts
  --core-build-dir <dir>   CMake build directory containing botflow-core & botflow-cli
  --ui-dist-dir <dir>      Desktop UI dist directory (default: clients/desktop/ui/dist)
  --shell-dist-dir <dir>   Desktop shell dist directory (default: clients/desktop/shell/dist)
  --electron-app <path>    Path to Electron.app runtime (or env BOTFLOW_ELECTRON_APP)
  --icon-icns <path>       Path to product .icns icon (or env BOTFLOW_MAC_ICON_ICNS)
  --version <ver>          Release version (default: 3.0.0)
  --sign-identity <id>     Apple Developer ID Application signing identity
  --fingerprint-cache <d>  BF-709 layer fingerprint cache directory
  --skip-sign              Use ad-hoc signature when Developer ID is unavailable
  --no-dmg                 Skip .dmg generation
  --no-zip                 Skip .zip generation (DMG still verified via readonly mount)
  -h, --help               Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --stage-dir) STAGE_DIR="$2"; shift 2 ;;
    --out-dir) OUT_DIR="$2"; shift 2 ;;
    --core-build-dir) CORE_BUILD_DIR="$2"; CORE_BUILD_DIR_EXPLICIT=1; shift 2 ;;
    --ui-dist-dir) UI_DIST_DIR="$2"; UI_DIST_DIR_EXPLICIT=1; shift 2 ;;
    --shell-dist-dir) SHELL_DIST_DIR="$2"; SHELL_DIST_DIR_EXPLICIT=1; shift 2 ;;
    --electron-app) ELECTRON_APP_SRC="$2"; shift 2 ;;
    --icon-icns) ICON_ICNS_SRC="$2"; shift 2 ;;
    --version) VERSION="$2"; shift 2 ;;
    --sign-identity) SIGN_IDENTITY="$2"; shift 2 ;;
    --fingerprint-cache) FINGERPRINT_CACHE_DIR="$2"; shift 2 ;;
    --skip-sign) SKIP_SIGN=1; shift ;;
    --no-dmg) BUILD_DMG=0; shift ;;
    --no-zip) BUILD_ZIP=0; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "[mac-pkg] ERROR: unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
done

bash "${REPO_ROOT}/packaging/common/check_fresh_baseline.sh" "${REPO_ROOT}"
GIT_HEAD_SHA="$(git -C "${REPO_ROOT}" rev-parse HEAD 2>/dev/null || echo "")"
if [[ -n "${FINGERPRINT_CACHE_DIR}" && -f "${FP_TOOL}" ]]; then
  FINGERPRINT_CACHE_DIR="$(abs_path "${FINGERPRINT_CACHE_DIR}")"
  CORE_CACHE_DIR="${FINGERPRINT_CACHE_DIR}/core"
  UI_CACHE_DIR="${FINGERPRINT_CACHE_DIR}/desktop_ui"
  mkdir -p "${CORE_CACHE_DIR}" "${UI_CACHE_DIR}"
  python3 "${FP_TOOL}" \
    --repo "${REPO_ROOT}" --os darwin --arch arm64 \
    --cache-dir "${FINGERPRINT_CACHE_DIR}" --write-manifest >/dev/null
  if python3 "${FP_TOOL}" \
    --repo "${REPO_ROOT}" --os darwin --arch arm64 \
    --check-cache core --cache-dir "${FINGERPRINT_CACHE_DIR}" --artifact-dir "${CORE_CACHE_DIR}" \
    --require-artifact botflow-core --require-artifact botflow-cli --require-artifact codex-acp; then
    CORE_CACHE_HIT=1
    echo "[mac-pkg] CACHE_HIT_REUSE layer=core dir=${CORE_CACHE_DIR}"
  else
    CORE_CACHE_HIT=0
    echo "[mac-pkg] CACHE_MISS_REBUILD layer=core dir=${CORE_CACHE_DIR}"
  fi
  if python3 "${FP_TOOL}" \
    --repo "${REPO_ROOT}" --os darwin --arch arm64 \
    --check-cache desktop_ui --cache-dir "${FINGERPRINT_CACHE_DIR}" --artifact-dir "${UI_CACHE_DIR}" \
    --require-artifact desktop_ui_bundle.tar.gz; then
    UI_CACHE_HIT=1
    echo "[mac-pkg] CACHE_HIT_REUSE layer=desktop_ui dir=${UI_CACHE_DIR}"
  else
    UI_CACHE_HIT=0
    echo "[mac-pkg] CACHE_MISS_REBUILD layer=desktop_ui dir=${UI_CACHE_DIR}"
  fi
fi

STAGE_DIR="$(abs_path "${STAGE_DIR:-${SCRIPT_DIR}/.staging}")"
OUT_DIR="$(abs_path "${OUT_DIR:-${SCRIPT_DIR}/dist}")"
CORE_BUILD_DIR="$(abs_path "${CORE_BUILD_DIR}")"
UI_DIST_DIR="$(abs_path "${UI_DIST_DIR}")"
SHELL_DIST_DIR="$(abs_path "${SHELL_DIST_DIR}")"

if [[ -z "${ELECTRON_APP_SRC}" ]]; then
  for cand in \
    "${REPO_ROOT}/node_modules/.pnpm/electron@33.4.11/node_modules/electron/dist/Electron.app" \
    "${REPO_ROOT}/../BotFlow_C/node_modules/.pnpm/electron@33.4.11/node_modules/electron/dist/Electron.app" \
    "${REPO_ROOT}/node_modules/electron/dist/Electron.app" \
    "${SHELL_SRC_DIR}/node_modules/electron/dist/Electron.app"; do
    if [[ -d "${cand}" ]]; then
      ELECTRON_APP_SRC="${cand}"
      break
    fi
  done
fi
if [[ -z "${ELECTRON_APP_SRC}" || ! -d "${ELECTRON_APP_SRC}" ]]; then
  echo "[mac-pkg] ERROR: Electron.app runtime not found. Set BOTFLOW_ELECTRON_APP or pass --electron-app <path>" >&2
  exit 1
fi
ELECTRON_APP_SRC="$(abs_path "${ELECTRON_APP_SRC}")"

if [[ -z "${ICON_ICNS_SRC}" ]]; then
  for ic in \
    "${REPO_ROOT}/release/.icon-icns/icon.icns" \
    "${REPO_ROOT}/../BotFlow_C/release/.icon-icns/icon.icns"; do
    if [[ -f "${ic}" ]]; then
      ICON_ICNS_SRC="${ic}"
      break
    fi
  done
fi
if [[ -n "${ICON_ICNS_SRC}" ]]; then
  ICON_ICNS_SRC="$(abs_path "${ICON_ICNS_SRC}")"
fi

APP_DIR="${STAGE_DIR}/BotFlow.app"
CONTENTS_DIR="${APP_DIR}/Contents"
MACOS_DIR="${CONTENTS_DIR}/MacOS"
RESOURCES_DIR="${CONTENTS_DIR}/Resources"
FRAMEWORKS_DIR="${CONTENTS_DIR}/Frameworks"
BIN_DIR="${RESOURCES_DIR}/bin"
APP_RES_DIR="${RESOURCES_DIR}/app"

echo "[mac-pkg] === Step 1: Validate inputs & embed Electron.app (arm64) ==="
echo "[mac-pkg] Using Electron runtime: ${ELECTRON_APP_SRC}"

if [[ "${CORE_CACHE_HIT}" -eq 1 ]]; then
  CORE_BIN_SRC="${CORE_CACHE_DIR}/botflow-core"
  CLI_BIN_SRC="${CORE_CACHE_DIR}/botflow-cli"
  CODEX_ACP_BIN_SRC="${CORE_CACHE_DIR}/codex-acp"
else
  if [[ -n "${FINGERPRINT_CACHE_DIR}" && "${CORE_BUILD_DIR_EXPLICIT}" -eq 0 && -f "${REPO_ROOT}/CMakeLists.txt" ]] \
      && grep -q "add_executable(botflow-core" "${REPO_ROOT}/CMakeLists.txt" 2>/dev/null \
      && command -v cmake >/dev/null 2>&1; then
    echo "[mac-pkg] Building botflow-core and botflow-cli (Release) into ${CORE_BUILD_DIR}..."
    cmake_gen_args=()
    command -v ninja >/dev/null 2>&1 && cmake_gen_args=(-G Ninja)
    cmake_launcher_args=()
    if command -v sccache >/dev/null 2>&1; then
      cmake_launcher_args=(-DCMAKE_C_COMPILER_LAUNCHER=sccache)
    elif command -v ccache >/dev/null 2>&1; then
      cmake_launcher_args=(-DCMAKE_C_COMPILER_LAUNCHER=ccache)
    fi
    cmake -S "${REPO_ROOT}" -B "${CORE_BUILD_DIR}" ${cmake_gen_args[@]+"${cmake_gen_args[@]}"} ${cmake_launcher_args[@]+"${cmake_launcher_args[@]}"} -DCMAKE_BUILD_TYPE=Release
    cmake --build "${CORE_BUILD_DIR}" --target botflow-core botflow-cli --parallel
  fi
  CORE_BIN_SRC="${CORE_BUILD_DIR}/botflow-core"
  CLI_BIN_SRC="${CORE_BUILD_DIR}/botflow-cli"
  CODEX_ACP_BIN_SRC="${CORE_BUILD_DIR}/codex-acp"
  [[ ! -f "${CORE_BIN_SRC}" && -f "${CORE_BUILD_DIR}/bin/botflow-core" ]] && CORE_BIN_SRC="${CORE_BUILD_DIR}/bin/botflow-core"
  [[ ! -f "${CLI_BIN_SRC}" && -f "${CORE_BUILD_DIR}/bin/botflow-cli" ]] && CLI_BIN_SRC="${CORE_BUILD_DIR}/bin/botflow-cli"
  [[ ! -f "${CODEX_ACP_BIN_SRC}" && -f "${CORE_BUILD_DIR}/bin/codex-acp" ]] && CODEX_ACP_BIN_SRC="${CORE_BUILD_DIR}/bin/codex-acp"
fi

for req_bin in "${CORE_BIN_SRC}" "${CLI_BIN_SRC}" "${CODEX_ACP_BIN_SRC}"; do
  if [[ ! -f "${req_bin}" ]]; then
    echo "[mac-pkg] ERROR: missing compiled binary: ${req_bin}" >&2
    exit 1
  fi
done
if [[ "${UI_CACHE_HIT}" -eq 0 ]]; then
  if [[ -n "${FINGERPRINT_CACHE_DIR}" && "${UI_DIST_DIR_EXPLICIT}" -eq 0 && -f "${REPO_ROOT}/clients/desktop/ui/package.json" ]] && command -v pnpm >/dev/null 2>&1; then
    echo "[mac-pkg] Building desktop UI into ${UI_DIST_DIR}..."
    (cd "${REPO_ROOT}/clients/desktop/ui" && pnpm install --frozen-lockfile --prefer-offline && pnpm build)
  fi
  if [[ -n "${FINGERPRINT_CACHE_DIR}" && "${SHELL_DIST_DIR_EXPLICIT}" -eq 0 && -f "${REPO_ROOT}/clients/desktop/shell/package.json" ]] && command -v pnpm >/dev/null 2>&1; then
    echo "[mac-pkg] Building desktop shell into ${SHELL_DIST_DIR}..."
    (cd "${REPO_ROOT}/clients/desktop/shell" && pnpm install --frozen-lockfile --prefer-offline && pnpm build)
  fi
  [[ -f "${UI_DIST_DIR}/index.html" ]] || { echo "[mac-pkg] ERROR: missing UI dist index.html at ${UI_DIST_DIR}" >&2; exit 1; }
  [[ -d "${SHELL_DIST_DIR}" ]] || { echo "[mac-pkg] ERROR: missing shell dist directory: ${SHELL_DIST_DIR}" >&2; exit 1; }
fi
[[ -f "${CACERT_SRC}" ]] || { echo "[mac-pkg] ERROR: missing bundled CA certificates at ${CACERT_SRC}" >&2; exit 1; }

rm -rf "${STAGE_DIR}"
mkdir -p "${STAGE_DIR}" "${OUT_DIR}"

# Copy Electron.app preserving Framework symlinks and xattrs via ditto
ditto "${ELECTRON_APP_SRC}" "${APP_DIR}"
rm -f "${RESOURCES_DIR}/default_app.asar"
if [[ -f "${MACOS_DIR}/Electron" ]]; then
  mv "${MACOS_DIR}/Electron" "${MACOS_DIR}/BotFlow"
fi
chmod 755 "${MACOS_DIR}/BotFlow"

# Normalize versioned macOS .framework symlinks (fixes dereferenced pnpm/archive caches where
# Versions/Current and top-level entries became physical copies, breaking codesign & tripling size).
if [[ -d "${FRAMEWORKS_DIR}" ]]; then
  for fw in "${FRAMEWORKS_DIR}"/*.framework; do
    [[ -d "${fw}/Versions/A" ]] || continue
    if [[ ! -L "${fw}/Versions/Current" ]]; then
      rm -rf "${fw}/Versions/Current"
      ln -s A "${fw}/Versions/Current"
    fi
    fw_name="$(basename "${fw}" .framework)"
    for entry in "${fw_name}" Helpers Libraries Resources Headers; do
      if [[ -e "${fw}/Versions/A/${entry}" && ! -L "${fw}/${entry}" ]]; then
        rm -rf "${fw}/${entry}"
        ln -s "Versions/Current/${entry}" "${fw}/${entry}"
      fi
    done
  done
fi

mkdir -p "${BIN_DIR}" "${RESOURCES_DIR}/certs" "${APP_RES_DIR}/ui" "${APP_RES_DIR}/shell"

cp "${CORE_BIN_SRC}" "${BIN_DIR}/botflow-core"
cp "${CLI_BIN_SRC}" "${BIN_DIR}/botflow-cli"
cp "${CODEX_ACP_BIN_SRC}" "${BIN_DIR}/codex-acp"
cp "${CACERT_SRC}" "${RESOURCES_DIR}/certs/cacert.pem"
chmod 755 "${BIN_DIR}/botflow-core" "${BIN_DIR}/botflow-cli" "${BIN_DIR}/codex-acp"
chmod 644 "${RESOURCES_DIR}/certs/cacert.pem"

echo "[mac-pkg] === Step 2: Copy UI/Shell dist, ESM package.json, Info.plist & icon ==="
if [[ "${UI_CACHE_HIT}" -eq 1 ]]; then
  echo "[mac-pkg] Extracting cached desktop_ui bundle: ${UI_CACHE_DIR}/desktop_ui_bundle.tar.gz"
  tar -xzf "${UI_CACHE_DIR}/desktop_ui_bundle.tar.gz" -C "${APP_RES_DIR}"
  rm -rf "${APP_RES_DIR}/shell/test" "${APP_RES_DIR}/shell/vitest.config."*
  [[ -f "${APP_RES_DIR}/ui/index.html" ]] || { echo "[mac-pkg] ERROR: cached desktop_ui bundle missing ui/index.html" >&2; exit 1; }
else
  cp -R "${UI_DIST_DIR}/." "${APP_RES_DIR}/ui/"
  cp -R "${SHELL_DIST_DIR}/." "${APP_RES_DIR}/shell/"
  rm -rf "${APP_RES_DIR}/shell/test" "${APP_RES_DIR}/shell/vitest.config."*
fi

# BF-275: Do not bundle demo plugin `workspace-notes` in production app; only copy real built-in plugins if present
rm -rf "${RESOURCES_DIR}/plugins/workspace-notes"
if [[ -d "${REPO_ROOT}/clients/desktop/plugins" ]]; then
  mkdir -p "${RESOURCES_DIR}/plugins"
  cp -R "${REPO_ROOT}/clients/desktop/plugins/." "${RESOURCES_DIR}/plugins/"
  rm -rf "${RESOURCES_DIR}/plugins/workspace-notes"
fi

# Ensure sandbox CJS preload entry is present in Resources/app/shell
PRELOAD_CJS_SRC="${SHELL_SRC_DIR}/common/preload-entry.cjs"
if [[ -f "${PRELOAD_CJS_SRC}" && ! -f "${APP_RES_DIR}/shell/common/preload-entry.cjs" ]]; then
  mkdir -p "${APP_RES_DIR}/shell/common"
  cp "${PRELOAD_CJS_SRC}" "${APP_RES_DIR}/shell/common/preload-entry.cjs"
fi

# Ensure canonical shell entrypoint main.js exists in Resources/app/shell
if [[ ! -f "${APP_RES_DIR}/shell/main.js" ]]; then
  if [[ -f "${APP_RES_DIR}/shell/common/main.js" ]]; then
    cat > "${APP_RES_DIR}/shell/main.js" <<'EOF'
// BotFlow Desktop Shell canonical entrypoint wrapper (macOS arm64 bundle).
export * from './common/main.js';
EOF
  else
    echo "[mac-pkg] ERROR: neither shell/dist/main.js nor shell/dist/common/main.js found" >&2
    exit 1
  fi
fi

# Write ESM package.json in Resources/app (Electron entrypoint, BF-P3-031)
ELECTRON_MAIN_REL="shell/common/electron-entry.js"
if [[ ! -f "${APP_RES_DIR}/${ELECTRON_MAIN_REL}" ]]; then
  echo "[mac-pkg] ERROR: missing compiled Electron entrypoint ${APP_RES_DIR}/${ELECTRON_MAIN_REL}; run 'pnpm --dir clients/desktop/shell build'" >&2
  exit 1
fi

if [[ -n "${FINGERPRINT_CACHE_DIR}" && -f "${FP_TOOL}" && "${UI_CACHE_HIT}" -eq 0 ]]; then
  mkdir -p "${UI_CACHE_DIR}"
  tar -C "${APP_RES_DIR}" -czf "${UI_CACHE_DIR}/desktop_ui_bundle.tar.gz" ui shell
  python3 "${FP_TOOL}" \
    --repo "${REPO_ROOT}" --os darwin --arch arm64 \
    --write-sidecar desktop_ui --cache-dir "${FINGERPRINT_CACHE_DIR}" \
    --artifact "${UI_CACHE_DIR}/desktop_ui_bundle.tar.gz"
fi

cat > "${APP_RES_DIR}/package.json" <<EOF
{
  "name": "botflow-desktop",
  "version": "${VERSION}",
  "private": true,
  "type": "module",
  "main": "${ELECTRON_MAIN_REL}"
}
EOF

# Negative staging cleanliness assertions (no redundant Resources/{ui,shell}, no test artifacts)
test ! -e "${RESOURCES_DIR}/ui"
test ! -e "${RESOURCES_DIR}/shell"
test ! -e "${APP_RES_DIR}/shell/test"
test ! -e "${APP_RES_DIR}/shell/vitest.config.js"

# Install product icon (BotFlow.icns)
if [[ -n "${ICON_ICNS_SRC}" && -f "${ICON_ICNS_SRC}" ]]; then
  cp "${ICON_ICNS_SRC}" "${RESOURCES_DIR}/BotFlow.icns"
  rm -f "${RESOURCES_DIR}/electron.icns"
  echo "[mac-pkg] Embedded product icon: ${ICON_ICNS_SRC}"
elif [[ -f "${RESOURCES_DIR}/electron.icns" ]]; then
  mv "${RESOURCES_DIR}/electron.icns" "${RESOURCES_DIR}/BotFlow.icns"
fi

if command -v plutil >/dev/null 2>&1; then
  plutil -lint "${INFO_PLIST_SRC}" >/dev/null
fi
cp "${INFO_PLIST_SRC}" "${CONTENTS_DIR}/Info.plist"
# Update CFBundleShortVersionString to match --version if overridden
if command -v plutil >/dev/null 2>&1; then
  plutil -replace CFBundleShortVersionString -string "${VERSION}" "${CONTENTS_DIR}/Info.plist"
fi

if [[ -f "${ENTITLEMENTS_SRC}" ]]; then
  if command -v plutil >/dev/null 2>&1; then
    plutil -lint "${ENTITLEMENTS_SRC}" >/dev/null
  fi
  cp "${ENTITLEMENTS_SRC}" "${RESOURCES_DIR}/entitlements.mac.plist"
fi

# BF-672: Rewrite Electron Helper*.app Bundle IDs (enforced even under --skip-sign) & verify 4 privacy keys
python3 - "${CONTENTS_DIR}/Info.plist" "${FRAMEWORKS_DIR}" "${VERSION}" <<'PY'
import plistlib
import re
import sys
from pathlib import Path

plist_path = Path(sys.argv[1])
frameworks_dir = Path(sys.argv[2])
expected_ver = sys.argv[3]

# 1. Rewrite nested Electron Helper*.app Info.plist CFBundleIdentifier away from com.github.Electron.helper
if frameworks_dir.is_dir():
    for helper_app in sorted(frameworks_dir.glob("*.app")):
        h_plist = helper_app / "Contents" / "Info.plist"
        if not h_plist.is_file():
            continue
        with h_plist.open("rb") as f:
            h_data = plistlib.load(f)
        h_name = helper_app.name
        m = re.search(r"\(([^)]+)\)", h_name)
        if m:
            suffix = re.sub(r"[^a-z0-9]+", "-", m.group(1).strip().lower()).strip("-")
            new_id = f"com.botflow.desktop.helper.{suffix}" if suffix else "com.botflow.desktop.helper"
        else:
            new_id = "com.botflow.desktop.helper"
        if h_data.get("CFBundleIdentifier") != new_id:
            h_data["CFBundleIdentifier"] = new_id
            with h_plist.open("wb") as f:
                plistlib.dump(h_data, f, fmt=plistlib.FMT_XML)

with plist_path.open("rb") as f:
    data = plistlib.load(f)

errors = []
if data.get("CFBundleIdentifier") != "com.botflow.desktop":
    errors.append(f"Unexpected CFBundleIdentifier: {data.get('CFBundleIdentifier')}")
if data.get("CFBundleExecutable") != "BotFlow":
    errors.append(f"Unexpected CFBundleExecutable: {data.get('CFBundleExecutable')}")
if data.get("NSPrincipalClass") != "AtomApplication":
    errors.append(f"NSPrincipalClass must be AtomApplication, got {data.get('NSPrincipalClass')}")
if data.get("CFBundleShortVersionString") != expected_ver:
    errors.append(f"Version mismatch in Info.plist: got {data.get('CFBundleShortVersionString')}, expected {expected_ver}")
if data.get("LSMinimumSystemVersion") != "13.0":
    errors.append(f"LSMinimumSystemVersion must be 13.0, got {data.get('LSMinimumSystemVersion')}")
if "ElectronAsarIntegrity" in data:
    errors.append("Stale ElectronAsarIntegrity must be removed when packaging Resources/app/")
for key in (
    "NSLocalNetworkUsageDescription",
    "NSScreenCaptureUsageDescription",
    "NSCameraUsageDescription",
    "NSMicrophoneUsageDescription",
):
    if not str(data.get(key, "")).strip():
        errors.append(f"Missing required Info.plist key: {key}")

if frameworks_dir.is_dir():
    for helper_app in sorted(frameworks_dir.glob("*.app")):
        h_plist = helper_app / "Contents" / "Info.plist"
        if not h_plist.is_file():
            continue
        with h_plist.open("rb") as f:
            h_data = plistlib.load(f)
        hid = str(h_data.get("CFBundleIdentifier", ""))
        if "com.github.Electron.helper" in hid or not hid.startswith("com.botflow.desktop."):
            errors.append(f"Helper {helper_app.name} has invalid CFBundleIdentifier: {hid}")

if errors:
    for err in errors:
        print(f"[mac-pkg] ERROR: {err}", file=sys.stderr)
    sys.exit(1)
print("[mac-pkg] Info.plist & Helper Bundle IDs verified (com.botflow.desktop.*, macOS 13.0+, 4 privacy keys, 0 Electron helper residuals)")
PY

echo "[mac-pkg] === Step 3: Verify arm64 Mach-O via lipo -info ==="
for bin_path in "${MACOS_DIR}/BotFlow" "${BIN_DIR}/botflow-core" "${BIN_DIR}/botflow-cli" "${BIN_DIR}/codex-acp"; do
  arch_info="$(lipo -info "${bin_path}")"
  echo "[mac-pkg] lipo -info $(basename "${bin_path}"): ${arch_info}"
  if [[ "${arch_info}" != *"arm64"* ]]; then
    echo "[mac-pkg] ERROR: ${bin_path} is not arm64: ${arch_info}" >&2
    exit 1
  fi
done

if [[ -n "${FINGERPRINT_CACHE_DIR}" && -f "${FP_TOOL}" && "${CORE_CACHE_HIT}" -eq 0 ]]; then
  mkdir -p "${CORE_CACHE_DIR}"
  cp "${BIN_DIR}/botflow-core" "${CORE_CACHE_DIR}/botflow-core"
  cp "${BIN_DIR}/botflow-cli" "${CORE_CACHE_DIR}/botflow-cli"
  cp "${BIN_DIR}/codex-acp" "${CORE_CACHE_DIR}/codex-acp"
  chmod 755 "${CORE_CACHE_DIR}/botflow-core" "${CORE_CACHE_DIR}/botflow-cli" "${CORE_CACHE_DIR}/codex-acp"
  python3 "${FP_TOOL}" \
    --repo "${REPO_ROOT}" --os darwin --arch arm64 \
    --write-sidecar core --cache-dir "${FINGERPRINT_CACHE_DIR}" \
    --artifact "${CORE_CACHE_DIR}/botflow-core" \
    --artifact "${CORE_CACHE_DIR}/botflow-cli" \
    --artifact "${CORE_CACHE_DIR}/codex-acp"
fi

echo "[mac-pkg] === Step 4: Inside-out codesign (Resources/bin/* + Frameworks/Helpers) ==="
resolve_developer_id_identity() {
  local team_filter="${BOTFLOW_MAC_TEAM_ID:-}"
  local raw_list
  raw_list="$(security find-identity -v -p codesigning 2>/dev/null || true)"
  python3 - "${raw_list}" "${team_filter}" <<'PY'
import re
import sys

raw = sys.argv[1]
team_filter = sys.argv[2].strip()
matches = []
seen = set()
for line in raw.splitlines():
    m = re.search(r'"(Developer ID Application:[^"]+)"', line)
    if not m:
        continue
    ident = m.group(1)
    if team_filter and f"({team_filter})" not in ident:
        continue
    if ident not in seen:
        seen.add(ident)
        matches.append(ident)

if len(matches) == 1:
    print(matches[0])
    sys.exit(0)
if len(matches) == 0:
    print("[mac-pkg] ERROR: no matching 'Developer ID Application:' signing identity found (fail-closed to protect macOS TCC). Set --sign-identity / BOTFLOW_MAC_SIGN_IDENTITY / BOTFLOW_MAC_TEAM_ID, or pass --skip-sign for dev ad-hoc.", file=sys.stderr)
    sys.exit(1)
print(f"[mac-pkg] ERROR: found {len(matches)} ambiguous 'Developer ID Application:' signing identities (fail-closed). Disambiguate with --sign-identity / BOTFLOW_MAC_SIGN_IDENTITY / BOTFLOW_MAC_TEAM_ID, or pass --skip-sign.", file=sys.stderr)
sys.exit(1)
PY
}

if [[ "${SKIP_SIGN}" -eq 0 && -z "${SIGN_IDENTITY}" ]]; then
  SIGN_IDENTITY="$(resolve_developer_id_identity)"
  echo "[mac-pkg] Auto-selected unique Developer ID Application identity from keychain"
fi

sign_target() {
  local target="$1"
  local explicit_id="${2:-}"
  if [[ "${SKIP_SIGN}" -eq 1 ]]; then
    local args=(--force --sign -)
    if [[ -n "${explicit_id}" ]]; then
      args+=(--identifier "${explicit_id}")
    fi
    codesign "${args[@]}" "${target}"
  else
    local args=(--force --options runtime --timestamp --sign "${SIGN_IDENTITY}")
    if [[ -n "${explicit_id}" ]]; then
      args+=(--identifier "${explicit_id}")
    fi
    if [[ -f "${ENTITLEMENTS_SRC}" ]]; then
      args+=(--entitlements "${ENTITLEMENTS_SRC}")
    fi
    codesign "${args[@]}" "${target}"
  fi
}

if command -v codesign >/dev/null 2>&1; then
  if [[ "${SKIP_SIGN}" -eq 1 ]]; then
    echo "[mac-pkg] WARN: --skip-sign active; applying ad-hoc codesign (dev only, not TCC-stable)"
  else
    echo "[mac-pkg] Signing with Developer ID Application + Hardened Runtime..."
  fi
  for bin_name in botflow-core botflow-cli codex-acp; do
    sign_target "${BIN_DIR}/${bin_name}" "com.botflow.desktop.${bin_name}"
  done
  if [[ -d "${FRAMEWORKS_DIR}" ]]; then
    # Sign nested dylibs/helpers inside Versions/A only, then each framework (Versions/A) & helper apps
    for fw in "${FRAMEWORKS_DIR}"/*.framework; do
      [[ -d "${fw}" ]] || continue
      fw_root="${fw}"
      [[ -d "${fw}/Versions/A" ]] && fw_root="${fw}/Versions/A"
      while IFS= read -r fw_bin; do
        sign_target "${fw_bin}"
      done < <(find "${fw_root}" -type f \( -name '*.dylib' -o -name 'chrome_crashpad_handler' -o -name 'ShipIt' \) | sort)
      sign_target "${fw_root}"
    done
    for helper in "${FRAMEWORKS_DIR}"/*.app; do
      [[ -d "${helper}" ]] && sign_target "${helper}"
    done
  fi
fi

echo "[mac-pkg] === Step 5: Generate release-manifest.json (SHA-256) & seal BotFlow.app ==="
MANIFEST_OUT="${RESOURCES_DIR}/release-manifest.json"
python3 - "${STAGE_DIR}" "${MANIFEST_OUT}" "${VERSION}" "${GIT_HEAD_SHA}" <<'PY'
import datetime
import hashlib
import json
import sys
from pathlib import Path

stage_dir = Path(sys.argv[1]).resolve()
manifest_out = Path(sys.argv[2]).resolve()
version = sys.argv[3]
git_sha = sys.argv[4]

ELECTRON_FW_REL = "BotFlow.app/Contents/Frameworks/Electron Framework.framework/Versions/A/Electron Framework"
files_map = {}
for fpath in sorted(stage_dir.rglob("*")):
    if fpath.is_symlink() or not fpath.is_file():
        continue
    if fpath.resolve() == manifest_out:
        continue
    rel = fpath.relative_to(stage_dir).as_posix()
    if "/_CodeSignature/" in rel or rel == "BotFlow.app/Contents/MacOS/BotFlow":
        continue
    if "/Contents/Frameworks/" in rel and rel != ELECTRON_FW_REL:
        continue
    h = hashlib.sha256()
    with fpath.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    files_map[rel] = h.hexdigest()

payload = {
    "platform": "mac-arm64",
    "version": version,
    "git_sha": git_sha,
    "generated_at_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    "files": files_map,
}
manifest_out.parent.mkdir(parents=True, exist_ok=True)
manifest_out.write_text(json.dumps(payload, indent=2, sort_keys=True) + "\n", encoding="utf-8")
print(f"[mac-pkg] Wrote {manifest_out} ({len(files_map)} entries)")
PY

if command -v codesign >/dev/null 2>&1; then
  # Sign main executable & outer .app bundle (without --deep so bin/* hashes stay unchanged)
  sign_target "${APP_DIR}"
  codesign --verify --deep --strict --verbose=2 "${APP_DIR}"
  # BF-672 post-sign identity gate: 0 com.github.Electron.helper residuals & valid TeamIdentifier when signed
  if [[ -d "${FRAMEWORKS_DIR}" ]]; then
    for helper in "${FRAMEWORKS_DIR}"/*.app; do
      [[ -d "${helper}" ]] || continue
      h_info="$(codesign -dv "${helper}" 2>&1 || true)"
      if [[ "${h_info}" == *"com.github.Electron.helper"* || "${h_info}" != *"Identifier=com.botflow.desktop."* ]]; then
        echo "[mac-pkg] ERROR: Helper $(basename "${helper}") signed with unexpected identifier" >&2
        exit 1
      fi
    done
  fi
  if [[ "${SKIP_SIGN}" -eq 0 ]]; then
    app_sig_info="$(codesign -dv "${APP_DIR}" 2>&1 || true)"
    if [[ "${app_sig_info}" == *"TeamIdentifier=not set"* || "${app_sig_info}" != *"TeamIdentifier="* ]]; then
      echo "[mac-pkg] ERROR: BotFlow.app missing valid TeamIdentifier after Developer ID signing" >&2
      exit 1
    fi
  fi
  echo "[mac-pkg] codesign --verify --deep --strict & BF-672 identity gate passed"
fi

echo "[mac-pkg] === Step 6: Build .dmg and optional .zip artifacts ==="
ZIP_PATH="${OUT_DIR}/BotFlow-${VERSION}-arm64.zip"
DMG_PATH="${OUT_DIR}/BotFlow-${VERSION}-arm64.dmg"
rm -f "${ZIP_PATH}" "${DMG_PATH}"

if [[ "${BUILD_ZIP}" -eq 1 ]]; then
  (cd "${STAGE_DIR}" && zip -r -y -q "${ZIP_PATH}" BotFlow.app)
  echo "[mac-pkg] Built ZIP: ${ZIP_PATH} ($(stat -f%z "${ZIP_PATH}" 2>/dev/null || wc -c < "${ZIP_PATH}") bytes)"
fi

if [[ "${BUILD_DMG}" -eq 1 ]]; then
  if command -v hdiutil >/dev/null 2>&1; then
    DMG_STAGE="${OUT_DIR}/.dmg_root"
    rm -rf "${DMG_STAGE}"
    mkdir -p "${DMG_STAGE}"
    ditto "${APP_DIR}" "${DMG_STAGE}/BotFlow.app"
    ln -s /Applications "${DMG_STAGE}/Applications"
    hdiutil create -volname "BotFlow ${VERSION}" \
      -srcfolder "${DMG_STAGE}" \
      -ov -format UDZO "${DMG_PATH}" >/dev/null
    rm -rf "${DMG_STAGE}"
    echo "[mac-pkg] Built DMG: ${DMG_PATH} ($(stat -f%z "${DMG_PATH}" 2>/dev/null || wc -c < "${DMG_PATH}") bytes)"
  else
    echo "[mac-pkg] WARN: hdiutil unavailable; skipped .dmg build"
  fi
fi

echo "[mac-pkg] === Step 7: Enforce BF-ARCH-14 dual-stage SHA-256 & mounted DMG codesign gate ==="
if [[ "${BUILD_ZIP}" -eq 1 && -f "${ZIP_PATH}" ]]; then
  echo "[mac-pkg] Checking Stage 2 ZIP artifact..."
  python3 "${CHECK_ARCH}" --root "${REPO_ROOT}" --check-packaging mac \
    --staging-dir "${STAGE_DIR}" \
    --artifact "${ZIP_PATH}"
fi

if [[ "${BUILD_DMG}" -eq 1 && -f "${DMG_PATH}" ]] && command -v hdiutil >/dev/null 2>&1; then
  echo "[mac-pkg] Checking Stage 2 DMG artifact via readonly mount..."
  DMG_MOUNT_POINT="$(mktemp -d "${TMPDIR:-/tmp}/bf_dmg_verify.XXXXXX")"
  DMG_MOUNT_POINT="$(cd "${DMG_MOUNT_POINT}" && pwd -P)"
  hdiutil attach -nobrowse -readonly -mountpoint "${DMG_MOUNT_POINT}" "${DMG_PATH}" >/dev/null
  DMG_ATTACHED=1
  if command -v codesign >/dev/null 2>&1; then
    codesign --verify --deep --strict "${DMG_MOUNT_POINT}/BotFlow.app"
    echo "[mac-pkg] Mounted DMG codesign --verify --deep --strict PASSED"
  fi
  test -f "${DMG_MOUNT_POINT}/BotFlow.app/Contents/Resources/app/package.json"
  test -f "${DMG_MOUNT_POINT}/BotFlow.app/Contents/Resources/app/shell/common/electron-entry.js"
  test -f "${DMG_MOUNT_POINT}/BotFlow.app/Contents/Resources/app/shell/common/preload-entry.cjs"
  test -f "${DMG_MOUNT_POINT}/BotFlow.app/Contents/Resources/app/ui/index.html"
  test -f "${DMG_MOUNT_POINT}/BotFlow.app/Contents/Resources/certs/cacert.pem"
  test ! -e "${DMG_MOUNT_POINT}/BotFlow.app/Contents/Resources/ui"
  test ! -e "${DMG_MOUNT_POINT}/BotFlow.app/Contents/Resources/shell"
  test ! -e "${DMG_MOUNT_POINT}/BotFlow.app/Contents/Resources/app/shell/test"
  test ! -e "${DMG_MOUNT_POINT}/BotFlow.app/Contents/Resources/app/shell/vitest.config.js"
  python3 "${CHECK_ARCH}" --root "${REPO_ROOT}" --check-packaging mac \
    --staging-dir "${STAGE_DIR}" \
    --artifact "${DMG_MOUNT_POINT}"
  cleanup_dmg_mount
  echo "[mac-pkg] Stage 2 DMG readonly-mount BF-ARCH-14 verification PASSED"
fi

if [[ -f "${REPO_ROOT}/tools/gate_fast_4piece.py" ]]; then
  python3 "${REPO_ROOT}/tools/gate_fast_4piece.py" \
    --repo "${REPO_ROOT}" --mode post-stage \
    --artifact-dir "${STAGE_DIR}" --expected-sha "${GIT_HEAD_SHA}" --os mac
fi

echo "[mac-pkg] SUCCESS: macOS arm64 Electron packaging & BF-ARCH-14 verification PASSED"
