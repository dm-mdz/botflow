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

VERSION=""
PACKAGE_LABEL=""
BRANCH_REF=""
BRANCH_TIER=""
BUILD_MODE=""
RC_NUM="${BOTFLOW_RC_NUM:-1}"
SHORT_SHA=0
VERSION_LABEL_TOOL="${REPO_ROOT}/packaging/common/version_label.py"
STAGE_DIR=""
OUT_DIR=""
CORE_BUILD_DIR="${REPO_ROOT}/build"
UI_DIST_DIR="${REPO_ROOT}/packages/ui/dist"
SHELL_DIST_DIR="${REPO_ROOT}/clients/desktop/shell/dist"
CORE_BUILD_DIR_EXPLICIT=0
UI_DIST_DIR_EXPLICIT=0
SHELL_DIST_DIR_EXPLICIT=0
SHELL_SRC_DIR="${REPO_ROOT}/clients/desktop/shell"
AFAR_HOST_SRC="${BOTFLOW_AFAR_HOST_BIN:-}"
AFAR_VIEWER_SRC="${BOTFLOW_AFAR_VIEWER_BIN:-}"
ALLOW_MISSING_AFAR_VIEWER=0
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
FAST_PACK="${BOTFLOW_FAST_PACK:-0}"
CLEAN_BUILD=0
DMG_MOUNT_POINT=""
DMG_ATTACHED=0
SECONDS=0
T_STEP_START=0
T_BUILD=0
T_SIGN=0
T_PACK=0
T_VERIFY=0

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
  --ui-dist-dir <dir>      Desktop UI dist directory (default: packages/ui/dist)
  --shell-dist-dir <dir>   Desktop shell dist directory (default: clients/desktop/shell/dist)
  --afar-host <path>       Path to darwin-arm64 afar-host v0.6.4 binary (or env BOTFLOW_AFAR_HOST_BIN)
  --afar-viewer <path>     Path to darwin-arm64 afar-viewer binary (or env BOTFLOW_AFAR_VIEWER_BIN)
  --allow-missing-afar-viewer  Dev-only opt-out allowing missing afar-viewer when source-lock.json exists
  --electron-app <path>    Path to Electron.app runtime (or env BOTFLOW_ELECTRON_APP)
  --icon-icns <path>       Path to product .icns icon (or env BOTFLOW_MAC_ICON_ICNS)
  --version <ver>          Frozen base semver (default: auto from CMakeLists.txt/package.json)
  --package-label <label>  Explicit DAO-148 tier package label (alias: --label)
  --branch-ref <ref>       Optional branch/ref hint for DAO-148 tier resolution (alias: --branch)
  --mode <mode>            Optional build mode (dev|rc|release), validated against branch tier
  --rc-num <N>             Trunk RC number N >= 1 (default: 1)
  --short-sha              Use 7-char HEAD short SHA label on proj/* tier
  --sign-identity <id>     Apple Developer ID Application signing identity
  --fingerprint-cache <d>  BF-709 layer fingerprint cache directory
  --skip-sign              Use ad-hoc signature when Developer ID is unavailable
  --no-dmg                 Skip .dmg generation
  --no-zip                 Skip .zip generation (DMG still verified via readonly mount)
  --fast                   Fast local/hotfix pack (zlib-level=1 DMG/ZIP; or env BOTFLOW_FAST_PACK=1)
  --no-fast                Disable fast compression even if BOTFLOW_FAST_PACK=1
  --clean                  Wipe CORE_BUILD_DIR before building (default: keep incremental)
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
    --afar-host) AFAR_HOST_SRC="$2"; shift 2 ;;
    --afar-viewer) AFAR_VIEWER_SRC="$2"; shift 2 ;;
    --allow-missing-afar-viewer) ALLOW_MISSING_AFAR_VIEWER=1; shift ;;
    --electron-app) ELECTRON_APP_SRC="$2"; shift 2 ;;
    --icon-icns) ICON_ICNS_SRC="$2"; shift 2 ;;
    --version) VERSION="$2"; shift 2 ;;
    --package-label|--label) PACKAGE_LABEL="$2"; shift 2 ;;
    --branch-ref|--branch) BRANCH_REF="$2"; shift 2 ;;
    --mode) BUILD_MODE="$2"; shift 2 ;;
    --rc-num) RC_NUM="$2"; shift 2 ;;
    --short-sha) SHORT_SHA=1; shift ;;
    --sign-identity) SIGN_IDENTITY="$2"; shift 2 ;;
    --fingerprint-cache) FINGERPRINT_CACHE_DIR="$2"; shift 2 ;;
    --skip-sign) SKIP_SIGN=1; shift ;;
    --no-dmg) BUILD_DMG=0; shift ;;
    --no-zip) BUILD_ZIP=0; shift ;;
    --fast) FAST_PACK=1; shift ;;
    --no-fast) FAST_PACK=0; shift ;;
    --clean) CLEAN_BUILD=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "[mac-pkg] ERROR: unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
done

if [[ ! -f "${VERSION_LABEL_TOOL}" ]]; then
  echo "[mac-pkg] ERROR: [DAO-148] missing version SSOT resolver: ${VERSION_LABEL_TOOL}" >&2
  exit 1
fi
vl_args=(--repo "${REPO_ROOT}" --check-no-semver-bump --format shell --rc-num "${RC_NUM}")
[[ -n "${VERSION}" ]] && vl_args+=(--base-version-arg "${VERSION}")
[[ -n "${PACKAGE_LABEL}" ]] && vl_args+=(--label "${PACKAGE_LABEL}")
[[ -n "${BRANCH_REF}" ]] && vl_args+=(--ref "${BRANCH_REF}")
[[ -n "${BUILD_MODE}" ]] && vl_args+=(--mode "${BUILD_MODE}")
[[ "${SHORT_SHA}" -eq 1 ]] && vl_args+=(--short-sha)
VL_SHELL_OUT="$(python3 "${VERSION_LABEL_TOOL}" "${vl_args[@]}")"
eval "${VL_SHELL_OUT}"
VERSION="${BASE_VERSION}"
echo "[mac-pkg] DAO-148 version resolved: tier=${BRANCH_TIER} branch=${BRANCH_REF} base=${VERSION} package_label=${PACKAGE_LABEL} mode=${BUILD_MODE}"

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
HELPERS_DIR="${CONTENTS_DIR}/Helpers"
BIN_DIR="${RESOURCES_DIR}/bin"
APP_RES_DIR="${RESOURCES_DIR}/app"

echo "[mac-pkg] === Step 1: Validate inputs & embed Electron.app (arm64) ==="
echo "[mac-pkg] Using Electron runtime: ${ELECTRON_APP_SRC} (fast=${FAST_PACK} clean=${CLEAN_BUILD})"
T_STEP_START=${SECONDS}

pnpm_install_if_needed() {
  local work_dir="$1"
  local lock_file="${work_dir}/pnpm-lock.yaml"
  local installed_lock="${work_dir}/node_modules/.pnpm/lock.yaml"
  if [[ -f "${lock_file}" && -f "${installed_lock}" ]] && cmp -s "${lock_file}" "${installed_lock}"; then
    echo "[mac-pkg] Skipping pnpm install in ${work_dir} (lockfile unchanged)"
    return 0
  fi
  (cd "${work_dir}" && pnpm install --frozen-lockfile --prefer-offline)
}

if [[ "${CLEAN_BUILD}" -eq 1 && -n "${CORE_BUILD_DIR}" ]]; then
  echo "[mac-pkg] --clean active: removing ${CORE_BUILD_DIR}"
  rm -rf "${CORE_BUILD_DIR}"
fi

if [[ "${CORE_CACHE_HIT}" -eq 1 ]]; then
  CORE_BIN_SRC="${CORE_CACHE_DIR}/botflow-core"
  CLI_BIN_SRC="${CORE_CACHE_DIR}/botflow-cli"
  CODEX_ACP_BIN_SRC="${CORE_CACHE_DIR}/codex-acp"
else
  if [[ ( ( -n "${FINGERPRINT_CACHE_DIR}" && "${CORE_BUILD_DIR_EXPLICIT}" -eq 0 ) || "${CLEAN_BUILD}" -eq 1 ) && -f "${REPO_ROOT}/CMakeLists.txt" ]] \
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
  if [[ -n "${FINGERPRINT_CACHE_DIR}" && "${UI_DIST_DIR_EXPLICIT}" -eq 0 && -f "${REPO_ROOT}/packages/ui/package.json" ]] && command -v pnpm >/dev/null 2>&1; then
    echo "[mac-pkg] Building desktop UI into ${UI_DIST_DIR}..."
    if [[ -f "${REPO_ROOT}/pnpm-workspace.yaml" ]]; then
      pnpm_install_if_needed "${REPO_ROOT}"
      (cd "${REPO_ROOT}" && pnpm --dir packages/ui run build)
    else
      pnpm_install_if_needed "${REPO_ROOT}/packages/ui"
      (cd "${REPO_ROOT}/packages/ui" && pnpm build)
    fi
  fi
  if [[ -n "${FINGERPRINT_CACHE_DIR}" && "${SHELL_DIST_DIR_EXPLICIT}" -eq 0 && -f "${REPO_ROOT}/clients/desktop/shell/package.json" ]] && command -v pnpm >/dev/null 2>&1; then
    echo "[mac-pkg] Building desktop shell into ${SHELL_DIST_DIR}..."
    if [[ -f "${REPO_ROOT}/pnpm-workspace.yaml" ]]; then
      pnpm_install_if_needed "${REPO_ROOT}"
      (cd "${REPO_ROOT}/clients/desktop/shell" && pnpm build)
    else
      pnpm_install_if_needed "${REPO_ROOT}/clients/desktop/shell"
      (cd "${REPO_ROOT}/clients/desktop/shell" && pnpm build)
    fi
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

mkdir -p "${BIN_DIR}" "${HELPERS_DIR}" "${RESOURCES_DIR}/certs" "${APP_RES_DIR}/ui" "${APP_RES_DIR}/shell"

verify_mac_afar_viewer_no_banned_libs() {
  local viewer_bin="$1"
  [[ -f "${viewer_bin}" ]] || { echo "[mac-pkg] ERROR: [BE-AUD-04] missing afar-viewer for otool check: ${viewer_bin}" >&2; exit 1; }
  command -v otool >/dev/null 2>&1 || { echo "[mac-pkg] ERROR: [BE-AUD-04] otool unavailable to verify zero WebKit/JavaScriptCore/Qt linkage on ${viewer_bin}" >&2; exit 1; }
  local otool_out
  if ! otool_out="$(otool -L "${viewer_bin}" 2>&1)"; then
    echo "[mac-pkg] ERROR: [BE-AUD-04] otool -L failed on ${viewer_bin}: ${otool_out}" >&2
    exit 1
  fi
  python3 - "${viewer_bin}" "${otool_out}" <<'PY'
import re, sys

bin_path = sys.argv[1]
otool_out = sys.argv[2]
banned = []
qt_re = re.compile(
    r"(?:^|/)(?:lib)?qt(?:[0-9]+[a-z0-9_-]*|(?:core|gui|widgets|network|quick|qml|web|sql|svg|multimedia|dbus|print|test)[a-z0-9_-]*)(?:[._/-]|$)",
    re.IGNORECASE,
)
for idx, raw_line in enumerate(otool_out.splitlines()):
    line = raw_line.strip()
    if not line or (idx == 0 and line.endswith(":")):
        continue
    lib_path = line.split(" (", 1)[0].strip()
    low = lib_path.lower()
    if "webkit" in low or "javascriptcore" in low or qt_re.search(lib_path):
        banned.append(lib_path)
if banned:
    raise SystemExit(
        f"[mac-pkg] ERROR: [BE-AUD-04] Banned framework/dylib linked in {bin_path}: {', '.join(banned)} "
        "(WebKit, JavaScriptCore, and Qt are forbidden in native afar-viewer)"
    )
print(f"[mac-pkg] otool -L banned-lib check PASS (WebKit/JavaScriptCore/Qt=0): {bin_path}")
PY
}

cp "${CORE_BIN_SRC}" "${BIN_DIR}/botflow-core"
cp "${CLI_BIN_SRC}" "${BIN_DIR}/botflow-cli"
cp "${CODEX_ACP_BIN_SRC}" "${BIN_DIR}/codex-acp"
AFAR_VIEWER_LOCK="${REPO_ROOT}/third/afar-viewer/source-lock.json"
AFAR_VIEWER_EXPLICIT=0
[[ -n "${AFAR_VIEWER_SRC}" ]] && AFAR_VIEWER_EXPLICIT=1
if [[ -z "${AFAR_VIEWER_SRC}" ]]; then
  for vcand in \
    "${REPO_ROOT}/third/afar-viewer/bin/darwin-arm64/afar-viewer" \
    "${REPO_ROOT}/third/afar-viewer/darwin-arm64/afar-viewer" \
    "${CORE_BUILD_DIR}/afar-viewer" \
    "${CORE_BUILD_DIR}/bin/afar-viewer"; do
    [[ -f "${vcand}" ]] && { AFAR_VIEWER_SRC="${vcand}"; break; }
  done
fi
if [[ -n "${AFAR_VIEWER_SRC}" ]]; then
  AFAR_VIEWER_SRC="$(abs_path "${AFAR_VIEWER_SRC}")"
  [[ -f "${AFAR_VIEWER_SRC}" ]] || { echo "[mac-pkg] ERROR: [BE-AUD-04] missing afar-viewer binary: ${AFAR_VIEWER_SRC}" >&2; exit 1; }
  [[ -f "${AFAR_VIEWER_LOCK}" ]] || { echo "[mac-pkg] ERROR: [BE-AUD-04] missing afar-viewer lock file: ${AFAR_VIEWER_LOCK}" >&2; exit 1; }
  python3 "${REPO_ROOT}/tools/stage_afar_host.py" \
    --lock "${AFAR_VIEWER_LOCK}" \
    --platform darwin-arm64 \
    --src "${AFAR_VIEWER_SRC}" \
    --out "${HELPERS_DIR}/afar-viewer" >/dev/null
  chmod 755 "${HELPERS_DIR}/afar-viewer"
  chmod 644 "${HELPERS_DIR}/afar-viewer.sha256"
  verify_mac_afar_viewer_no_banned_libs "${HELPERS_DIR}/afar-viewer"
elif [[ -f "${AFAR_VIEWER_LOCK}" ]]; then
  if [[ "${ALLOW_MISSING_AFAR_VIEWER}" -eq 1 ]]; then
    echo "[mac-pkg] WARN: [BE-AUD-04] --allow-missing-afar-viewer active; skipping darwin-arm64 afar-viewer"
  else
    echo "[mac-pkg] ERROR: [BE-AUD-04] missing darwin-arm64 afar-viewer binary (locked by third/afar-viewer/source-lock.json). Pass --afar-viewer <path>, set BOTFLOW_AFAR_VIEWER_BIN, or pass --allow-missing-afar-viewer (dev only)." >&2
    exit 1
  fi
elif [[ "${AFAR_VIEWER_EXPLICIT}" -eq 1 ]]; then
  echo "[mac-pkg] ERROR: [BE-AUD-04] explicit afar-viewer requested but missing lock file: ${AFAR_VIEWER_LOCK}" >&2
  exit 1
else
  echo "[mac-pkg] WARN: third/afar-viewer/source-lock.json absent and no afar-viewer supplied; skipping afar-viewer"
fi
cp "${CACERT_SRC}" "${RESOURCES_DIR}/certs/cacert.pem"
# T4-ISS-14: Compile shared Apple Swift on-device streaming ASR helper (arm64 macOS 13.0+)
MACOS_ASR_CORE_SRC="${REPO_ROOT}/clients/mobile_shells/ios/Bridges/AppleNativeAsrCore.swift"
MACOS_ASR_CLI_SRC="${REPO_ROOT}/clients/desktop/shell/plat/mac/asr/MacAsrCliMain.swift"
if [[ ! -f "${MACOS_ASR_CORE_SRC}" || ! -f "${MACOS_ASR_CLI_SRC}" ]]; then
  echo "[mac-pkg] ERROR: missing macOS native ASR Swift sources" >&2
  exit 1
fi
swiftc -O -parse-as-library -target arm64-apple-macos13.0 \
  -framework Speech -framework AVFoundation \
  "${MACOS_ASR_CORE_SRC}" "${MACOS_ASR_CLI_SRC}" \
  -o "${BIN_DIR}/botflow-macos-asr"
chmod 755 "${BIN_DIR}/botflow-core" "${BIN_DIR}/botflow-cli" "${BIN_DIR}/codex-acp" "${BIN_DIR}/botflow-macos-asr"
chmod 644 "${RESOURCES_DIR}/certs/cacert.pem"

# BF-823 GAP-05: Unify macOS afar-host v0.6.4 into BotFlow.app/Contents/Helpers/afar-host (+ .sha256 sidecar)
if [[ -z "${AFAR_HOST_SRC}" ]]; then
  for cand in \
    "${CORE_BUILD_DIR}/afar-host" \
    "${CORE_BUILD_DIR}/bin/afar-host" \
    "${REPO_ROOT}/third/afar-host/bin/darwin-arm64/afar-host" \
    "${REPO_ROOT}/third/afar-host/darwin-arm64/afar-host"; do
    if [[ -f "${cand}" ]]; then
      AFAR_HOST_SRC="${cand}"
      break
    fi
  done
fi
if [[ -z "${AFAR_HOST_SRC}" || ! -f "${AFAR_HOST_SRC}" ]]; then
  echo "[mac-pkg] ERROR: missing darwin-arm64 afar-host binary (v0.6.4). Pass --afar-host <path> or set BOTFLOW_AFAR_HOST_BIN" >&2
  exit 1
fi
AFAR_HOST_SRC="$(abs_path "${AFAR_HOST_SRC}")"
AFAR_META_FILE="${STAGE_DIR}/.afar_host_meta.json"
python3 "${REPO_ROOT}/tools/stage_afar_host.py" \
  --lock "${REPO_ROOT}/third/afar-host/source-lock.json" \
  --platform darwin-arm64 \
  --src "${AFAR_HOST_SRC}" \
  --out "${HELPERS_DIR}/afar-host" \
  --meta-out "${AFAR_META_FILE}" >/dev/null
chmod 755 "${HELPERS_DIR}/afar-host"
chmod 644 "${HELPERS_DIR}/afar-host.sha256"

CUA_META_FILE="${STAGE_DIR}/.cua_driver_meta.json"
cua_stage_args=(--platform darwin-arm64 --out "${HELPERS_DIR}/cua-driver" --meta-out "${CUA_META_FILE}")
if [[ -n "${BOTFLOW_CUA_LOCAL_CACHE:-}" ]]; then
  cua_stage_args+=(--local-cache "${BOTFLOW_CUA_LOCAL_CACHE}")
fi
python3 "${REPO_ROOT}/tools/stage_cua_driver.py" "${cua_stage_args[@]}" >/dev/null
chmod 755 "${HELPERS_DIR}/cua-driver"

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

# DEF-S5B-LWD-07: Install macOS menu-bar template tray icons (22x22 & 44x44 monochrome alpha PNGs)
TRAY_ICON_SRC="${REPO_ROOT}/packages/ui/src/assets/app-icon.png"
[[ ! -f "${TRAY_ICON_SRC}" && -f "${REPO_ROOT}/build-res/icon.png" ]] && TRAY_ICON_SRC="${REPO_ROOT}/build-res/icon.png"
if [[ ! -f "${TRAY_ICON_SRC}" ]]; then
  echo "[mac-pkg] ERROR: missing source PNG for macOS trayTemplate icons: ${TRAY_ICON_SRC}" >&2
  exit 1
fi
mkdir -p "${RESOURCES_DIR}/icons"
python3 - "${TRAY_ICON_SRC}" "${RESOURCES_DIR}/icons/trayTemplate.png" "${RESOURCES_DIR}/icons/trayTemplate@2x.png" <<'PY'
import shutil, struct, subprocess, sys, tempfile, zlib
from pathlib import Path

src, out_1x, out_2x = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])

def png_chunk(ctype: bytes, payload: bytes) -> bytes:
    return struct.pack(">I", len(payload)) + ctype + payload + struct.pack(">I", zlib.crc32(ctype + payload) & 0xFFFFFFFF)

def to_monochrome_template_png(in_png: Path, out_png: Path) -> None:
    raw = in_png.read_bytes()
    if raw[:8] != b"\x89PNG\r\n\x1a\n":
        raise RuntimeError(f"Not a PNG: {in_png}")
    w, h, bd, ct = struct.unpack(">IIBB", raw[16:26])
    if bd != 8 or ct not in (2, 6):
        shutil.copy2(in_png, out_png)
        return
    bpp = 4 if ct == 6 else 3
    pos, idat = 8, bytearray()
    while pos < len(raw):
        length = struct.unpack(">I", raw[pos:pos + 4])[0]
        ctype = raw[pos + 4:pos + 8]
        if ctype == b"IDAT":
            idat.extend(raw[pos + 8:pos + 8 + length])
        pos += 12 + length
    decomp = zlib.decompress(bytes(idat))
    stride = w * bpp
    prev = bytearray(stride)
    out_scanlines = bytearray()
    idx = 0
    # Preserve dark interior eyes/features as anti-aliased transparent cutouts
    # inside the monochrome macOS Template silhouette (cloud body luma >= 105; eye cores <= 68).
    cut_lo, cut_hi = 68, 104
    cut_span = float(cut_hi - cut_lo)
    for _ in range(h):
        flt = decomp[idx]; idx += 1
        row = bytearray(decomp[idx:idx + stride]); idx += stride
        for x in range(stride):
            a = row[x - bpp] if x >= bpp else 0
            b = prev[x]
            c = prev[x - bpp] if x >= bpp else 0
            if flt == 1: row[x] = (row[x] + a) & 0xFF
            elif flt == 2: row[x] = (row[x] + b) & 0xFF
            elif flt == 3: row[x] = (row[x] + ((a + b) >> 1)) & 0xFF
            elif flt == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                row[x] = (row[x] + (a if (pa <= pb and pa <= pc) else (b if pb <= pc else c))) & 0xFF
        prev = row
        out_scanlines.append(0)
        for px in range(w):
            off = px * bpp
            r, g, b_ch = row[off], row[off + 1], row[off + 2]
            alpha = row[off + 3] if bpp == 4 else 255
            if alpha > 20:
                lum = (299 * r + 587 * g + 114 * b_ch) // 1000
                if lum <= cut_lo:
                    alpha = 0
                elif lum < cut_hi:
                    t = (lum - cut_lo) / cut_span
                    t = t * t * (3.0 - 2.0 * t)
                    alpha = int(round(alpha * t))
            out_scanlines.extend((0, 0, 0, alpha))
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)
    out_png.write_bytes(b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", ihdr) + png_chunk(b"IDAT", zlib.compress(bytes(out_scanlines), 9)) + png_chunk(b"IEND", b""))

with tempfile.TemporaryDirectory() as td:
    for size, dst in ((22, out_1x), (44, out_2x)):
        resized = Path(td) / f"tray_{size}.png"
        if shutil.which("sips"):
            subprocess.run(["sips", "-z", str(size), str(size), str(src), "--out", str(resized)], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        else:
            shutil.copy2(src, resized)
        to_monochrome_template_png(resized, dst)
        assert dst.is_file() and dst.stat().st_size > 0, f"failed to write {dst}"
print(f"[mac-pkg] Embedded macOS template tray icons: {out_1x.name} ({out_1x.stat().st_size}B), {out_2x.name} ({out_2x.stat().st_size}B)")
PY
chmod 644 "${RESOURCES_DIR}/icons/trayTemplate.png" "${RESOURCES_DIR}/icons/trayTemplate@2x.png"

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
    "NSSpeechRecognitionUsageDescription",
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
print("[mac-pkg] Info.plist & Helper Bundle IDs verified (com.botflow.desktop.*, macOS 13.0+, 5 privacy keys, 0 Electron helper residuals)")
PY

echo "[mac-pkg] === Step 3: Verify arm64 Mach-O via lipo -info ==="
lipo_targets=("${MACOS_DIR}/BotFlow" "${BIN_DIR}/botflow-core" "${BIN_DIR}/botflow-cli" "${BIN_DIR}/codex-acp" "${BIN_DIR}/botflow-macos-asr" "${HELPERS_DIR}/cua-driver" "${HELPERS_DIR}/afar-host")
[[ -f "${HELPERS_DIR}/afar-viewer" ]] && lipo_targets+=("${HELPERS_DIR}/afar-viewer")
for bin_path in "${lipo_targets[@]}"; do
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

T_BUILD=$((SECONDS - T_STEP_START))
T_STEP_START=${SECONDS}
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

is_already_signed_hardened() {
  local target="$1"
  local expected_id="${2:-}"
  [[ "${SKIP_SIGN}" -eq 0 && -n "${SIGN_IDENTITY}" ]] || return 1
  codesign --verify --strict "${target}" >/dev/null 2>&1 || return 1
  local info
  info="$(codesign -dv --verbose=2 "${target}" 2>&1 || true)"
  [[ "${info}" == *"Authority=${SIGN_IDENTITY}"* && "${info}" == *"(runtime)"* ]] || return 1
  if [[ -n "${expected_id}" ]]; then
    printf '%s\n' "${info}" | grep -Fxq "Identifier=${expected_id}" || return 1
  fi
  return 0
}

verify_signed_identifier() {
  local target="$1"
  local expected_id="$2"
  [[ "${SKIP_SIGN}" -eq 0 ]] || return 0
  if ! codesign --verify --strict "${target}" >/dev/null 2>&1; then
    echo "[mac-pkg] ERROR: [BF-1121] post-sign codesign --verify --strict failed on ${target}" >&2
    exit 1
  fi
  local info
  info="$(codesign -dv --verbose=2 "${target}" 2>&1 || true)"
  if ! printf '%s\n' "${info}" | grep -Fxq "Identifier=${expected_id}"; then
    local actual_id
    actual_id="$(printf '%s\n' "${info}" | grep -m1 '^Identifier=' || echo 'Identifier=<missing>')"
    echo "[mac-pkg] ERROR: [BF-1121] post-sign Identifier mismatch on ${target}: expected Identifier=${expected_id}, got ${actual_id}" >&2
    exit 1
  fi
  if [[ "${info}" != *"Authority=${SIGN_IDENTITY}"* || "${info}" != *"(runtime)"* ]]; then
    echo "[mac-pkg] ERROR: [BF-1121] post-sign Authority/Hardened Runtime check failed on ${target} (expected ${SIGN_IDENTITY} + runtime)" >&2
    exit 1
  fi
  echo "[mac-pkg] [BF-1121] post-sign Identifier check PASS: ${target} -> Identifier=${expected_id}"
}

if command -v codesign >/dev/null 2>&1; then
  if [[ "${SKIP_SIGN}" -eq 1 ]]; then
    echo "[mac-pkg] WARN: --skip-sign active; applying ad-hoc codesign (dev only, not TCC-stable)"
  else
    echo "[mac-pkg] Signing with Developer ID Application + Hardened Runtime..."
  fi
  bin_sign_list=(botflow-core botflow-cli codex-acp botflow-macos-asr)
  for bin_name in "${bin_sign_list[@]}"; do
    if is_already_signed_hardened "${BIN_DIR}/${bin_name}" "com.botflow.desktop.${bin_name}"; then
      echo "[mac-pkg] Preserving existing hardened Developer ID signature on ${bin_name} (com.botflow.desktop.${bin_name})"
    else
      sign_target "${BIN_DIR}/${bin_name}" "com.botflow.desktop.${bin_name}"
    fi
  done
  # BF-761: Sign bundled Contents/Helpers/cua-driver with hardened runtime BEFORE sealing outer .app
  sign_target "${HELPERS_DIR}/cua-driver" "com.botflow.desktop.cua-driver"
  # BF-823 / BF-1121: Sign bundled Contents/Helpers/afar-host inside-out (Developer ID) with explicit com.botflow.desktop.afar-host & refresh .sha256
  if is_already_signed_hardened "${HELPERS_DIR}/afar-host" "com.botflow.desktop.afar-host"; then
    echo "[mac-pkg] Preserving existing hardened Developer ID signature on Contents/Helpers/afar-host (com.botflow.desktop.afar-host)"
  else
    sign_target "${HELPERS_DIR}/afar-host" "com.botflow.desktop.afar-host"
  fi
  verify_signed_identifier "${HELPERS_DIR}/afar-host" "com.botflow.desktop.afar-host"
  python3 - "${HELPERS_DIR}/afar-host" "${HELPERS_DIR}/afar-host.sha256" <<'PY'
import hashlib, sys
from pathlib import Path
bp = Path(sys.argv[1])
sp = Path(sys.argv[2])
h = hashlib.sha256()
with bp.open("rb") as f:
    for chunk in iter(lambda: f.read(65536), b""):
        h.update(chunk)
sp.write_text(f"{h.hexdigest()}  {bp.name}\n", encoding="utf-8")
PY
  chmod 644 "${HELPERS_DIR}/afar-host.sha256"
  sign_target "${HELPERS_DIR}/afar-host.sha256" "com.botflow.desktop.afar-host.sha256"
  if [[ -f "${HELPERS_DIR}/afar-viewer" ]]; then
    if is_already_signed_hardened "${HELPERS_DIR}/afar-viewer" "com.botflow.desktop.afar-viewer"; then
      echo "[mac-pkg] Preserving existing hardened Developer ID signature on Contents/Helpers/afar-viewer (com.botflow.desktop.afar-viewer)"
    else
      sign_target "${HELPERS_DIR}/afar-viewer" "com.botflow.desktop.afar-viewer"
    fi
    verify_signed_identifier "${HELPERS_DIR}/afar-viewer" "com.botflow.desktop.afar-viewer"
    verify_mac_afar_viewer_no_banned_libs "${HELPERS_DIR}/afar-viewer"
    python3 -c 'import hashlib,pathlib,sys; p=pathlib.Path(sys.argv[1]); pathlib.Path(sys.argv[2]).write_text(f"{hashlib.sha256(p.read_bytes()).hexdigest()}  {p.name}\n",encoding="utf-8")' "${HELPERS_DIR}/afar-viewer" "${HELPERS_DIR}/afar-viewer.sha256"
    chmod 644 "${HELPERS_DIR}/afar-viewer.sha256"
    sign_target "${HELPERS_DIR}/afar-viewer.sha256" "com.botflow.desktop.afar-viewer.sha256"
  fi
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
python3 - "${STAGE_DIR}" "${MANIFEST_OUT}" "${VERSION}" "${GIT_HEAD_SHA}" "${CUA_META_FILE}" "${AFAR_META_FILE}" "${PACKAGE_LABEL}" "${BRANCH_TIER}" "${BRANCH_REF}" <<'PY'
import datetime
import hashlib
import json
import sys
from pathlib import Path

stage_dir = Path(sys.argv[1]).resolve()
manifest_out = Path(sys.argv[2]).resolve()
version = sys.argv[3]
git_sha = sys.argv[4]
cua_meta_path = Path(sys.argv[5]) if len(sys.argv) > 5 else None
afar_meta_path = Path(sys.argv[6]) if len(sys.argv) > 6 else None
package_label = sys.argv[7] if len(sys.argv) > 7 else version
branch_tier = sys.argv[8] if len(sys.argv) > 8 else ""
branch_ref = sys.argv[9] if len(sys.argv) > 9 else ""

ELECTRON_FW_REL = "BotFlow.app/Contents/Frameworks/Electron Framework.framework/Versions/A/Electron Framework"
skip_paths = {manifest_out}
if cua_meta_path:
    skip_paths.add(cua_meta_path.resolve())
if afar_meta_path:
    skip_paths.add(afar_meta_path.resolve())

files_map = {}
for fpath in sorted(stage_dir.rglob("*")):
    if fpath.is_symlink() or not fpath.is_file():
        continue
    if fpath.resolve() in skip_paths:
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

cua_info = {}
if cua_meta_path and cua_meta_path.is_file():
    raw_cua = json.loads(cua_meta_path.read_text(encoding="utf-8"))
    cua_rel = "BotFlow.app/Contents/Helpers/cua-driver"
    cua_info = {
        "version": raw_cua.get("version", ""),
        "probed_version": raw_cua.get("probed_version", ""),
        "path": cua_rel,
        "sha256": files_map.get(cua_rel, raw_cua.get("sha256", "")),
        "license": raw_cua.get("license", "MIT"),
    }

afar_info = {}
if afar_meta_path and afar_meta_path.is_file():
    raw_afar = json.loads(afar_meta_path.read_text(encoding="utf-8"))
    afar_rel = "BotFlow.app/Contents/Helpers/afar-host"
    afar_info = {
        "version": raw_afar.get("version", "0.6.4"),
        "protocol": raw_afar.get("protocol", "af_direct_proto_v6"),
        "path": afar_rel,
        "sha256_sidecar": f"{afar_rel}.sha256",
        "sha256": files_map.get(afar_rel, raw_afar.get("sha256", "")),
        "pre_sign_sha256": raw_afar.get("sha256", ""),
        "license": raw_afar.get("license", "Apache-2.0"),
    }

payload = {
    "platform": "mac-arm64",
    "version": version,
    "package_label": package_label,
    "branch_tier": branch_tier,
    "branch_ref": branch_ref,
    "git_sha": git_sha,
    "generated_at_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    "cua_driver": cua_info,
    "afar_host": afar_info,
    "files": files_map,
}
manifest_out.parent.mkdir(parents=True, exist_ok=True)
manifest_out.write_text(json.dumps(payload, indent=2, sort_keys=True) + "\n", encoding="utf-8")
print(f"[mac-pkg] Wrote {manifest_out} ({len(files_map)} entries)")
PY
rm -f "${CUA_META_FILE}" "${AFAR_META_FILE}"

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

T_SIGN=$((SECONDS - T_STEP_START))
T_STEP_START=${SECONDS}
echo "[mac-pkg] === Step 6: Build .dmg and optional .zip artifacts ==="
ZIP_PATH="${OUT_DIR}/BotFlow-${PACKAGE_LABEL}-arm64.zip"
DMG_PATH="${OUT_DIR}/BotFlow-${PACKAGE_LABEL}-arm64.dmg"
rm -f "${ZIP_PATH}" "${DMG_PATH}"

if [[ "${BUILD_ZIP}" -eq 1 ]]; then
  if [[ "${FAST_PACK}" -eq 1 ]]; then
    (cd "${STAGE_DIR}" && zip -1 -r -y -q "${ZIP_PATH}" BotFlow.app)
  else
    (cd "${STAGE_DIR}" && zip -r -y -q "${ZIP_PATH}" BotFlow.app)
  fi
  echo "[mac-pkg] Built ZIP: ${ZIP_PATH} ($(stat -f%z "${ZIP_PATH}" 2>/dev/null || wc -c < "${ZIP_PATH}") bytes)"
fi

if [[ "${BUILD_DMG}" -eq 1 ]]; then
  if command -v hdiutil >/dev/null 2>&1; then
    DMG_STAGE="${OUT_DIR}/.dmg_root"
    rm -rf "${DMG_STAGE}"
    mkdir -p "${DMG_STAGE}"
    ditto "${APP_DIR}" "${DMG_STAGE}/BotFlow.app"
    ln -s /Applications "${DMG_STAGE}/Applications"
    dmg_extra_args=()
    if [[ "${FAST_PACK}" -eq 1 ]]; then
      dmg_extra_args=(-imagekey zlib-level=1)
      echo "[mac-pkg] Fast DMG mode active: hdiutil -format UDZO -imagekey zlib-level=1"
    fi
    hdiutil create -volname "BotFlow ${PACKAGE_LABEL}" \
      -srcfolder "${DMG_STAGE}" \
      -ov -format UDZO ${dmg_extra_args[@]+"${dmg_extra_args[@]}"} "${DMG_PATH}" >/dev/null
    rm -rf "${DMG_STAGE}"
    echo "[mac-pkg] Built DMG: ${DMG_PATH} ($(stat -f%z "${DMG_PATH}" 2>/dev/null || wc -c < "${DMG_PATH}") bytes)"
  else
    echo "[mac-pkg] WARN: hdiutil unavailable; skipped .dmg build"
  fi
fi

T_PACK=$((SECONDS - T_STEP_START))
T_STEP_START=${SECONDS}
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

T_VERIFY=$((SECONDS - T_STEP_START))
echo "[mac-pkg][TIMING] fast=${FAST_PACK} clean=${CLEAN_BUILD} total=${SECONDS}s build=${T_BUILD}s sign=${T_SIGN}s pack=${T_PACK}s verify=${T_VERIFY}s"
echo "[mac-pkg] SUCCESS: macOS arm64 Electron packaging & BF-ARCH-14 verification PASSED"
