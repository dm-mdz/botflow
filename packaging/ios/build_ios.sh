#!/usr/bin/env bash
set -euo pipefail

# BotFlow v3.0 Universal iOS / iPadOS thin-shell IPA packager (BF-261 dual-stage gate).
# Targets shipping `clients/mobile_shells/ios/BotFlowTablet.xcodeproj` (scheme `BotFlowTablet`)
# embedding compiled `packages/ui/dist` and canonical `clients/mobile_shells/bridge/bf_mobile_host_shim.js`.
#
# Supports:
#   --stage-only               Stage Payload/BotFlowTablet.app + static checks + release-manifest.json
#   --stage-dir <dir>          Explicit staging root (default: <repo>/packaging/ios/.staging)
#   --out-dir <dir>            Output directory for .ipa (default: <repo>/packaging/ios/dist)
#   --ui-dist <dir>            Prebuilt Svelte 5 UI dist (default: <repo>/packages/ui/dist)
#   --desktop-dist <dir>       Alias for --ui-dist
#   --app-bundle <path>        Optional prebuilt BotFlowTablet.app bundle for staging/manifest checks
#   --version <ver>            Release version string (default: 3.1.0)
#   --configuration <cfg>      Xcode build configuration (default: Release)
#   --bundle-id <id>           Bundle identifier override (default: io.botflow.portable)
#   --team-id <id>             Apple Development Team ID (or BOTFLOW_APPLE_TEAM_ID env; never hardcoded)
#   --export-options <plist>   Optional xcodebuild ExportOptions.plist for signed IPA export
#   --archive-path <xcarchive> Optional .xcarchive path for xcodebuild -exportArchive
#   --derived-data <dir>       Explicit xcodebuild DerivedData path
#   --skip-codesign            Build unsigned iOS bundle (CODE_SIGNING_ALLOWED=NO)
#   --fingerprint-cache <dir>  BF-709 layer fingerprint cache directory

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
IOS_SHELL_DIR="${REPO_ROOT}/clients/mobile_shells/ios"
IOS_XCODEPROJ="${IOS_SHELL_DIR}/BotFlowTablet.xcodeproj"
IOS_SCHEME="BotFlowTablet"
BRIDGE_SHIM_SRC="${REPO_ROOT}/clients/mobile_shells/bridge/bf_mobile_host_shim.js"
SPEC_FILE="${SCRIPT_DIR}/manifest.spec.json"
CHECK_ARCH="${REPO_ROOT}/tools/check_arch.py"

VERSION="3.1.0"
CONFIGURATION="Release"
BUNDLE_ID="io.botflow.portable"
TEAM_ID="${BOTFLOW_APPLE_TEAM_ID:-}"
STAGE_ONLY=0
SKIP_CODESIGN=0
STAGE_DIR=""
OUT_DIR=""
UI_DIST_DIR=""
UI_DIST_EXPLICIT=0
APP_BUNDLE_SRC=""
EXPORT_OPTIONS_PLIST=""
ARCHIVE_PATH=""
DERIVED_DATA_DIR=""
FINGERPRINT_CACHE_DIR=""
FAST_PACK="${BOTFLOW_FAST_PACK:-0}"
CLEAN_BUILD=0
SECONDS=0
T_STEP_START=0
T_VALIDATE=0
T_XCODE=0
T_PACK=0

abs_path() {
  python3 -c 'import os,sys; print(os.path.abspath(sys.argv[1]))' "$1"
}

usage() {
  cat <<'EOF'
Usage: build_ios.sh [options]
  --stage-only                 Stage Payload/BotFlowTablet.app and verify manifests without xcodebuild archive
  --stage-dir <dir>            Staging root directory (default: packaging/ios/.staging)
  --out-dir <dir>              Output directory for BotFlow-<ver>-ios.ipa (default: packaging/ios/dist)
  --ui-dist <dir>              Compiled shared UI dist directory (default: packages/ui/dist)
  --desktop-dist <dir>         Alias for --ui-dist
  --app-bundle <path>          Optional prebuilt BotFlowTablet.app directory to stage
  --version <ver>              Release version (default: 3.1.0)
  --configuration <cfg>        Xcode configuration: Release | AppStoreRelease | Debug (default: Release)
  --bundle-id <id>             PRODUCT_BUNDLE_IDENTIFIER override (default: io.botflow.portable)
  --team-id <id>               Apple Team ID (or BOTFLOW_APPLE_TEAM_ID env var)
  --export-options <plist>     xcodebuild ExportOptions.plist for signed IPA export
  --archive-path <xcarchive>   Path to .xcarchive for xcodebuild -exportArchive
  --derived-data <dir>         Explicit DerivedData path for xcodebuild
  --skip-codesign              Pass CODE_SIGNING_ALLOWED=NO to xcodebuild
  --fingerprint-cache <dir>    BF-709 layer fingerprint cache directory
  --fast                       Fast local/hotfix pack (parallel targets + fast zip; or env BOTFLOW_FAST_PACK=1)
  --no-fast                    Disable fast pack even if BOTFLOW_FAST_PACK=1
  --clean                      Wipe DerivedData before xcodebuild (default: keep persistent incremental DerivedData)
  -h, --help                   Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --stage-only)
      STAGE_ONLY=1
      shift
      ;;
    --skip-codesign)
      SKIP_CODESIGN=1
      shift
      ;;
    --stage-dir|--staging-dir)
      STAGE_DIR="$2"
      shift 2
      ;;
    --out-dir)
      OUT_DIR="$2"
      shift 2
      ;;
    --ui-dist|--desktop-dist)
      UI_DIST_DIR="$2"
      UI_DIST_EXPLICIT=1
      shift 2
      ;;
    --app-bundle)
      APP_BUNDLE_SRC="$2"
      shift 2
      ;;
    --version)
      VERSION="$2"
      shift 2
      ;;
    --configuration)
      CONFIGURATION="$2"
      shift 2
      ;;
    --bundle-id)
      BUNDLE_ID="$2"
      shift 2
      ;;
    --team-id)
      TEAM_ID="$2"
      shift 2
      ;;
    --export-options)
      EXPORT_OPTIONS_PLIST="$2"
      shift 2
      ;;
    --archive-path)
      ARCHIVE_PATH="$2"
      shift 2
      ;;
    --derived-data)
      DERIVED_DATA_DIR="$2"
      shift 2
      ;;
    --fingerprint-cache)
      FINGERPRINT_CACHE_DIR="$2"
      shift 2
      ;;
    --fast)
      FAST_PACK=1
      shift
      ;;
    --no-fast)
      FAST_PACK=0
      shift
      ;;
    --clean)
      CLEAN_BUILD=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "[ios-pkg] ERROR: unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

bash "${REPO_ROOT}/packaging/common/check_fresh_baseline.sh" "${REPO_ROOT}"
GIT_HEAD_SHA="$(git -C "${REPO_ROOT}" rev-parse HEAD 2>/dev/null || echo "")"
if [[ -n "${FINGERPRINT_CACHE_DIR}" && -f "${REPO_ROOT}/tools/layer_fingerprint.py" ]]; then
  FINGERPRINT_CACHE_DIR="$(abs_path "${FINGERPRINT_CACHE_DIR}")"
  python3 "${REPO_ROOT}/tools/layer_fingerprint.py" \
    --repo "${REPO_ROOT}" --os ios --arch arm64 \
    --cache-dir "${FINGERPRINT_CACHE_DIR}" --write-manifest >/dev/null
fi

STAGE_DIR="$(abs_path "${STAGE_DIR:-${SCRIPT_DIR}/.staging}")"
OUT_DIR="$(abs_path "${OUT_DIR:-${SCRIPT_DIR}/dist}")"
UI_DIST_DIR="$(abs_path "${UI_DIST_DIR:-${REPO_ROOT}/packages/ui/dist}")"
DERIVED_DATA_DIR="$(abs_path "${DERIVED_DATA_DIR:-${OUT_DIR}/.derived_data}")"
if [[ -n "${APP_BUNDLE_SRC}" ]]; then
  APP_BUNDLE_SRC="$(abs_path "${APP_BUNDLE_SRC}")"
fi
if [[ -n "${EXPORT_OPTIONS_PLIST}" ]]; then
  EXPORT_OPTIONS_PLIST="$(abs_path "${EXPORT_OPTIONS_PLIST}")"
fi
if [[ -n "${ARCHIVE_PATH}" ]]; then
  ARCHIVE_PATH="$(abs_path "${ARCHIVE_PATH}")"
fi

INFO_PLIST_SRC="${IOS_SHELL_DIR}/Info.plist"
PRIVACY_MANIFEST_SRC="${IOS_SHELL_DIR}/PrivacyInfo.xcprivacy"
H264_BRIDGE_SRC="${IOS_SHELL_DIR}/Bridges/TabletH264SurfaceBridge.swift"
AFAR_DECODER_SRC="${IOS_SHELL_DIR}/Bridges/AfarStreamDecoder.swift"
POC_HTML_SRC="${IOS_SHELL_DIR}/Resources/poc_step0.html"

echo "[ios-pkg] === Step 1: Validate iOS Thin Shell (BotFlowTablet.xcodeproj), Info.plist, PrivacyInfo, VideoToolbox & Swift ==="
echo "[ios-pkg] Mode: fast=${FAST_PACK} clean=${CLEAN_BUILD} derived_data=${DERIVED_DATA_DIR}"
T_STEP_START=${SECONDS}

for req_path in "${IOS_XCODEPROJ}/project.pbxproj" "${INFO_PLIST_SRC}" "${PRIVACY_MANIFEST_SRC}" "${BRIDGE_SHIM_SRC}" "${SPEC_FILE}"; do
  if [[ ! -f "${req_path}" ]]; then
    echo "[ios-pkg] ERROR: missing required source file: ${req_path}" >&2
    exit 1
  fi
done

if command -v plutil >/dev/null 2>&1; then
  plutil -lint "${INFO_PLIST_SRC}" >/dev/null
  plutil -lint "${PRIVACY_MANIFEST_SRC}" >/dev/null
fi

python3 - "${INFO_PLIST_SRC}" "${IOS_XCODEPROJ}/project.pbxproj" "${IOS_SCHEME}" "${BRIDGE_SHIM_SRC}" <<'PY'
import plistlib
import sys
from pathlib import Path

plist_path = Path(sys.argv[1])
pbxproj_path = Path(sys.argv[2])
scheme_name = sys.argv[3]
shim_path = Path(sys.argv[4])

with plist_path.open("rb") as f:
    data = plistlib.load(f)

errors = []
if data.get("UIRequiresFullScreen") is not False:
    errors.append("UIRequiresFullScreen must be false for iPadOS Split View / Slide Over")
for perm in (
    "NSCameraUsageDescription",
    "NSFaceIDUsageDescription",
    "NSLocalNetworkUsageDescription",
    "NSMicrophoneUsageDescription",
):
    if not str(data.get(perm, "")).strip():
        errors.append(f"Missing required Info.plist key: {perm}")

iphone_orients = set(data.get("UISupportedInterfaceOrientations") or [])
if "UIInterfaceOrientationPortrait" not in iphone_orients:
    errors.append(f"iPhone portrait orientation missing: {sorted(iphone_orients)}")

ipad_orients = set(data.get("UISupportedInterfaceOrientations~ipad") or [])
required_ipad_orients = {
    "UIInterfaceOrientationPortrait",
    "UIInterfaceOrientationPortraitUpsideDown",
    "UIInterfaceOrientationLandscapeLeft",
    "UIInterfaceOrientationLandscapeRight",
}
if not required_ipad_orients.issubset(ipad_orients):
    errors.append(f"iPad orientations incomplete: {sorted(ipad_orients)}")

pbx_text = pbxproj_path.read_text(encoding="utf-8")
if f"name = {scheme_name};" not in pbx_text:
    errors.append(f"Xcode target '{scheme_name}' not found in {pbxproj_path}")
if "bf_mobile_host_shim.js" not in pbx_text:
    errors.append("Xcode build phase missing canonical bf_mobile_host_shim.js sync")
if "packages/ui/dist" not in pbx_text:
    errors.append("Xcode build phase must reference packages/ui/dist")
if "control_only_rpc_forbidden" not in shim_path.read_text(encoding="utf-8"):
    errors.append("AUD-15 control-only guard missing in bf_mobile_host_shim.js")

if errors:
    for err in errors:
        print(f"[ios-pkg] ERROR: {err}", file=sys.stderr)
    sys.exit(1)
print("[ios-pkg] Info.plist & BotFlowTablet.xcodeproj verified (UIRequiresFullScreen=false, iPad 4-orientations, packages/ui/dist + canonical shim OK)")
PY

if [[ ! -f "${H264_BRIDGE_SRC}" ]]; then
  echo "[ios-pkg] ERROR: missing H.264 VideoToolbox bridge: ${H264_BRIDGE_SRC}" >&2
  exit 1
fi
if ! grep -q "VideoToolbox" "${H264_BRIDGE_SRC}" || ! grep -q "VTDecompressionSession" "${H264_BRIDGE_SRC}"; then
  echo "[ios-pkg] ERROR: VideoToolbox / VTDecompressionSession symbols missing in ${H264_BRIDGE_SRC}" >&2
  exit 1
fi
if [[ ! -f "${AFAR_DECODER_SRC}" ]]; then
  echo "[ios-pkg] ERROR: missing Afar HEVC decoder: ${AFAR_DECODER_SRC}" >&2
  exit 1
fi
if ! grep -q "VideoToolbox" "${AFAR_DECODER_SRC}" || ! grep -q "AVSampleBufferDisplayLayer" "${AFAR_DECODER_SRC}"; then
  echo "[ios-pkg] ERROR: VideoToolbox / AVSampleBufferDisplayLayer symbols missing in ${AFAR_DECODER_SRC}" >&2
  exit 1
fi
echo "[ios-pkg] VideoToolbox hardware decoder symbols verified in TabletH264SurfaceBridge.swift & AfarStreamDecoder.swift"

if command -v swiftc >/dev/null 2>&1; then
  SWIFT_FILES=()
  while IFS= read -r f; do
    SWIFT_FILES+=("$f")
  done < <(find "${IOS_SHELL_DIR}" -name '*.swift' -not -path '*/Tests/*' | sort)
  if [[ ${#SWIFT_FILES[@]} -gt 0 ]]; then
    swiftc -parse "${SWIFT_FILES[@]}"
    echo "[ios-pkg] swiftc -parse passed (${#SWIFT_FILES[@]} Swift files)"
  fi
fi

python3 "${CHECK_ARCH}" --root "${REPO_ROOT}" --check-portable >/dev/null
echo "[ios-pkg] BF-ARCH mobile/client isolation check passed"

T_VALIDATE=$((SECONDS - T_STEP_START))
T_STEP_START=${SECONDS}
echo "[ios-pkg] === Step 2: Stage Payload/BotFlowTablet.app & Sync desktop_ui + bf_mobile_host_shim.js ==="
STAGE_APP="${STAGE_DIR}/Payload/BotFlowTablet.app"
rm -rf "${STAGE_DIR}"
mkdir -p "${STAGE_APP}/desktop_ui" "${OUT_DIR}"

if [[ "${CLEAN_BUILD}" -eq 1 && -n "${DERIVED_DATA_DIR}" ]]; then
  echo "[ios-pkg] --clean active: removing DerivedData at ${DERIVED_DATA_DIR}"
  rm -rf "${DERIVED_DATA_DIR}"
fi

if [[ -n "${APP_BUNDLE_SRC}" ]]; then
  if [[ ! -d "${APP_BUNDLE_SRC}" ]]; then
    echo "[ios-pkg] ERROR: --app-bundle path not found: ${APP_BUNDLE_SRC}" >&2
    exit 1
  fi
  rm -rf "${STAGE_APP}"
  cp -R "${APP_BUNDLE_SRC}" "${STAGE_APP}"
  mkdir -p "${STAGE_APP}/desktop_ui"
elif [[ "${STAGE_ONLY}" -eq 0 ]]; then
  if ! command -v xcodebuild >/dev/null 2>&1; then
    echo "[ios-pkg] ERROR: xcodebuild not found; use --stage-only or run on macOS with Xcode installed" >&2
    exit 1
  fi
  if [[ ! -f "${UI_DIST_DIR}/index.html" ]]; then
    echo "[ios-pkg] ERROR: shared UI dist missing at ${UI_DIST_DIR}/index.html; run 'pnpm --dir packages/ui run build' or pass --ui-dist <dir>" >&2
    exit 1
  fi

  XCODE_ARGS=(
    -project "${IOS_XCODEPROJ}"
    -scheme "${IOS_SCHEME}"
    -configuration "${CONFIGURATION}"
    -sdk iphoneos
    -derivedDataPath "${DERIVED_DATA_DIR}"
    "PRODUCT_BUNDLE_IDENTIFIER=${BUNDLE_ID}"
    "MARKETING_VERSION=${VERSION}"
    "BOTFLOW_DESKTOP_DIST_DIR=${UI_DIST_DIR}"
  )
  if [[ "${FAST_PACK}" -eq 1 ]]; then
    XCODE_ARGS+=(-parallelizeTargets)
  fi
  if [[ "${SKIP_CODESIGN}" -eq 1 ]]; then
    XCODE_ARGS+=(CODE_SIGNING_ALLOWED=NO)
  else
    if [[ -n "${TEAM_ID}" ]]; then
      XCODE_ARGS+=("BOTFLOW_APPLE_TEAM_ID=${TEAM_ID}" -allowProvisioningUpdates)
    fi
  fi

  if [[ -n "${EXPORT_OPTIONS_PLIST}" && "${SKIP_CODESIGN}" -eq 0 ]]; then
    ARCHIVE_PATH="${ARCHIVE_PATH:-${OUT_DIR}/BotFlowTablet-${VERSION}.xcarchive}"
    rm -rf "${ARCHIVE_PATH}"
    echo "[ios-pkg] Archiving ${IOS_SCHEME} (${CONFIGURATION}) -> ${ARCHIVE_PATH}"
    xcodebuild "${XCODE_ARGS[@]}" archive -archivePath "${ARCHIVE_PATH}"
    BUILT_APP="${ARCHIVE_PATH}/Products/Applications/BotFlowTablet.app"
  else
    echo "[ios-pkg] Building ${IOS_SCHEME} (${CONFIGURATION}, iphoneos)..."
    xcodebuild "${XCODE_ARGS[@]}" build
    BUILT_APP="${DERIVED_DATA_DIR}/Build/Products/${CONFIGURATION}-iphoneos/BotFlowTablet.app"
  fi

  if [[ ! -d "${BUILT_APP}" ]]; then
    echo "[ios-pkg] ERROR: xcodebuild did not produce ${BUILT_APP}" >&2
    exit 1
  fi
  rm -rf "${STAGE_APP}"
  cp -R "${BUILT_APP}" "${STAGE_APP}"
  mkdir -p "${STAGE_APP}/desktop_ui"
else
  cp "${INFO_PLIST_SRC}" "${STAGE_APP}/Info.plist"
  cp "${PRIVACY_MANIFEST_SRC}" "${STAGE_APP}/PrivacyInfo.xcprivacy"
fi

# Always ensure desktop_ui (when present) and canonical bf_mobile_host_shim.js are synced into staging
if [[ "${UI_DIST_EXPLICIT}" -eq 1 && ! -f "${UI_DIST_DIR}/index.html" ]]; then
  echo "[ios-pkg] ERROR: explicit --ui-dist missing index.html: ${UI_DIST_DIR}" >&2
  exit 1
fi
if [[ -f "${UI_DIST_DIR}/index.html" ]]; then
  cp -R "${UI_DIST_DIR}/." "${STAGE_APP}/desktop_ui/"
  echo "[ios-pkg] Synced desktop_ui from ${UI_DIST_DIR}"
elif [[ ! -f "${STAGE_APP}/desktop_ui/index.html" ]]; then
  if [[ "${STAGE_ONLY}" -eq 0 ]]; then
    echo "[ios-pkg] ERROR: desktop_ui/index.html missing in built bundle and ${UI_DIST_DIR}" >&2
    exit 1
  fi
  echo "[ios-pkg] INFO: ${UI_DIST_DIR}/index.html not present in --stage-only mode; staged metadata + canonical shim only."
fi

cp "${BRIDGE_SHIM_SRC}" "${STAGE_APP}/desktop_ui/bf_mobile_host_shim.js"
cp "${BRIDGE_SHIM_SRC}" "${STAGE_APP}/desktop_ui/bf_tablet_host_shim.js"
if [[ -f "${POC_HTML_SRC}" ]]; then
  cp "${POC_HTML_SRC}" "${STAGE_APP}/desktop_ui/poc_step0.html"
fi

APP_BIN="${STAGE_APP}/BotFlowTablet"
if [[ -f "${APP_BIN}" ]]; then
  if command -v lipo >/dev/null 2>&1; then
    ARCH_INFO="$(lipo -info "${APP_BIN}")"
    echo "[ios-pkg] lipo -info BotFlowTablet: ${ARCH_INFO}"
    if [[ "${ARCH_INFO}" != *"arm64"* ]]; then
      echo "[ios-pkg] ERROR: BotFlowTablet binary is not arm64: ${ARCH_INFO}" >&2
      exit 1
    fi
  fi
  if command -v otool >/dev/null 2>&1; then
    if ! otool -L "${APP_BIN}" | grep -q "VideoToolbox"; then
      echo "[ios-pkg] ERROR: BotFlowTablet binary does not link VideoToolbox.framework" >&2
      exit 1
    fi
    echo "[ios-pkg] otool -L verified VideoToolbox linkage in BotFlowTablet"
  fi
fi

T_XCODE=$((SECONDS - T_STEP_START))
T_STEP_START=${SECONDS}
echo "[ios-pkg] === Step 3: Generate Payload/BotFlowTablet.app/release-manifest.json (Full Recursive desktop_ui/** SHA-256) ==="
MANIFEST_OUT="${STAGE_APP}/release-manifest.json"
python3 - "${STAGE_DIR}" "${MANIFEST_OUT}" "${VERSION}" "${GIT_HEAD_SHA}" "${BRIDGE_SHIM_SRC}" "${UI_DIST_DIR}" <<'PY'
import datetime
import hashlib
import json
import sys
from pathlib import Path

stage_dir = Path(sys.argv[1]).resolve()
manifest_out = Path(sys.argv[2]).resolve()
version = sys.argv[3]
git_sha = sys.argv[4]
shim_src = Path(sys.argv[5]).resolve()
ui_dist_dir = Path(sys.argv[6]).resolve()

def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()

files_map = {}
for fpath in sorted(stage_dir.rglob("*")):
    if not fpath.is_file():
        continue
    if fpath.resolve() == manifest_out:
        continue
    rel = fpath.relative_to(stage_dir).as_posix()
    # Mirror packaging/mac/build_mac.sh: exclude _CodeSignature and the outer
    # bundle executable whose LC_CODE_SIGNATURE seals release-manifest.json.
    if "/_CodeSignature/" in rel or rel == "Payload/BotFlowTablet.app/BotFlowTablet":
        continue
    files_map[rel] = sha256_file(fpath)

shim_rel = "Payload/BotFlowTablet.app/desktop_ui/bf_mobile_host_shim.js"
if shim_rel not in files_map:
    raise SystemExit(f"[ios-pkg] ERROR: missing canonical shim in staging: {shim_rel}")
expected_shim_sha = sha256_file(shim_src)
if files_map[shim_rel] != expected_shim_sha:
    raise SystemExit(f"[ios-pkg] ERROR: bf_mobile_host_shim.js SHA mismatch: staged={files_map[shim_rel]} canonical={expected_shim_sha}")

# If packages/ui/dist was synced, verify 100% recursive file-by-file SHA-256 parity
desktop_ui_count = sum(1 for k in files_map if k.startswith("Payload/BotFlowTablet.app/desktop_ui/"))
if (ui_dist_dir / "index.html").is_file():
    for src_f in sorted(ui_dist_dir.rglob("*")):
        if not src_f.is_file():
            continue
        rel_ui = src_f.relative_to(ui_dist_dir).as_posix()
        key = f"Payload/BotFlowTablet.app/desktop_ui/{rel_ui}"
        if key not in files_map:
            raise SystemExit(f"[ios-pkg] ERROR: missing synced desktop_ui file in staging: {key}")
        if files_map[key] != sha256_file(src_f):
            raise SystemExit(f"[ios-pkg] ERROR: desktop_ui SHA mismatch for {key}")

payload = {
    "platform": "ios-arm64",
    "version": version,
    "git_sha": git_sha,
    "generated_at_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    "shim_sha256": expected_shim_sha,
    "desktop_ui_file_count": desktop_ui_count,
    "files": files_map,
}
manifest_out.parent.mkdir(parents=True, exist_ok=True)
manifest_out.write_text(json.dumps(payload, indent=2, sort_keys=True) + "\n", encoding="utf-8")
print(f"[ios-pkg] Wrote {manifest_out} ({len(files_map)} total entries, {desktop_ui_count} desktop_ui/** files, shim={expected_shim_sha[:12]})")
PY

if [[ "${STAGE_ONLY}" -eq 1 ]]; then
  echo "[ios-pkg] --stage-only complete at ${STAGE_DIR}"
  if [[ -f "${APP_BIN}" && -f "${STAGE_APP}/desktop_ui/index.html" ]]; then
    python3 "${CHECK_ARCH}" --root "${REPO_ROOT}" --check-packaging ios --staging-dir "${STAGE_DIR}" --artifact "${STAGE_DIR}"
  else
    python3 - "${STAGE_DIR}" "${MANIFEST_OUT}" "${VERSION}" <<'PY'
import hashlib
import json
import sys
from pathlib import Path

stage_dir = Path(sys.argv[1]).resolve()
manifest_path = Path(sys.argv[2]).resolve()
expected_ver = sys.argv[3]
manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
assert manifest.get("version") == expected_ver, f"version mismatch: {manifest.get('version')}"
files = manifest.get("files") or {}
for required in (
    "Payload/BotFlowTablet.app/Info.plist",
    "Payload/BotFlowTablet.app/PrivacyInfo.xcprivacy",
    "Payload/BotFlowTablet.app/desktop_ui/bf_mobile_host_shim.js",
):
    assert required in files, f"missing manifest entry: {required}"
    actual = hashlib.sha256((stage_dir / required).read_bytes()).hexdigest()
    assert files[required] == actual, f"sha mismatch for {required}"
print(f"[ios-pkg] --stage-only manifest self-check PASS ({len(files)} entries verified)")
PY
    echo "[ios-pkg] INFO: Pass --app-bundle <BotFlowTablet.app> and --ui-dist <dist> (or run full iOS build) for strict BF-ARCH-14 binary IPA check."
  fi
  T_PACK=$((SECONDS - T_STEP_START))
  echo "[ios-pkg][TIMING] fast=${FAST_PACK} clean=${CLEAN_BUILD} total=${SECONDS}s validate=${T_VALIDATE}s xcode=${T_XCODE}s pack_verify=${T_PACK}s"
  exit 0
fi

echo "[ios-pkg] === Step 4: Package IPA & Run BF-ARCH-14 Dual-Stage Gate ==="
IPA_PATH="${OUT_DIR}/BotFlow-${VERSION}-ios.ipa"
rm -f "${IPA_PATH}"

if [[ -n "${EXPORT_OPTIONS_PLIST}" && "${SKIP_CODESIGN}" -eq 0 ]]; then
  if [[ ! -f "${EXPORT_OPTIONS_PLIST}" ]]; then
    echo "[ios-pkg] ERROR: --export-options plist not found: ${EXPORT_OPTIONS_PLIST}" >&2
    exit 1
  fi
  if [[ -z "${ARCHIVE_PATH}" || ! -d "${ARCHIVE_PATH}" ]]; then
    echo "[ios-pkg] ERROR: .xcarchive not found at ${ARCHIVE_PATH:-<unset>}; pass --archive-path <xcarchive> or build without --app-bundle" >&2
    exit 1
  fi
  EXPORT_DIR="${OUT_DIR}/.xcode_export"
  rm -rf "${EXPORT_DIR}"
  mkdir -p "${EXPORT_DIR}"
  echo "[ios-pkg] Exporting signed IPA via xcodebuild -exportArchive using ${EXPORT_OPTIONS_PLIST}"
  xcodebuild -exportArchive \
    -archivePath "${ARCHIVE_PATH}" \
    -exportPath "${EXPORT_DIR}" \
    -exportOptionsPlist "${EXPORT_OPTIONS_PLIST}"
  EXPORTED_IPA="$(find "${EXPORT_DIR}" -maxdepth 2 -name '*.ipa' | head -n 1 || true)"
  if [[ -z "${EXPORTED_IPA}" || ! -f "${EXPORTED_IPA}" ]]; then
    echo "[ios-pkg] ERROR: xcodebuild -exportArchive did not produce an .ipa in ${EXPORT_DIR}" >&2
    exit 1
  fi
  mv "${EXPORTED_IPA}" "${IPA_PATH}"
  rm -rf "${EXPORT_DIR}"
  echo "[ios-pkg] Exported signed IPA: ${IPA_PATH}"
else
  if [[ "${SKIP_CODESIGN}" -eq 0 && -d "${STAGE_APP}/_CodeSignature" ]] && command -v codesign >/dev/null 2>&1; then
    IOS_CS_INFO="$(codesign -dvv "${STAGE_APP}" 2>&1)"
    IOS_SIGN_AUTH="$(printf '%s\n' "${IOS_CS_INFO}" | sed -n 's/^Authority=//p' | head -n 1)"
    if [[ -n "${IOS_SIGN_AUTH}" ]]; then
      IOS_ENT_TMP="$(mktemp "${TMPDIR:-/tmp}/bf_ios_ent.XXXXXX.plist")"
      if codesign -d --entitlements - --xml "${STAGE_APP}" > "${IOS_ENT_TMP}" 2>/dev/null && grep -q '<plist' "${IOS_ENT_TMP}"; then
        codesign --force --sign "${IOS_SIGN_AUTH}" --entitlements "${IOS_ENT_TMP}" "${STAGE_APP}"
      else
        codesign --force --sign "${IOS_SIGN_AUTH}" "${STAGE_APP}"
      fi
      rm -f "${IOS_ENT_TMP}"
      codesign --verify --deep --strict --verbose=2 "${STAGE_APP}"
      echo "[ios-pkg] Re-sealed ${STAGE_APP} with '${IOS_SIGN_AUTH}' after release-manifest.json injection"
    fi
  fi
  if [[ "${FAST_PACK}" -eq 1 ]]; then
    (cd "${STAGE_DIR}" && zip -1 -r -y -q "${IPA_PATH}" Payload)
  else
    (cd "${STAGE_DIR}" && zip -r -y -q "${IPA_PATH}" Payload)
  fi
  echo "[ios-pkg] Built IPA: ${IPA_PATH}"
fi

python3 "${CHECK_ARCH}" --root "${REPO_ROOT}" --check-packaging ios \
  --staging-dir "${STAGE_DIR}" \
  --artifact "${IPA_PATH}"

T_PACK=$((SECONDS - T_STEP_START))
echo "[ios-pkg][TIMING] fast=${FAST_PACK} clean=${CLEAN_BUILD} total=${SECONDS}s validate=${T_VALIDATE}s xcode=${T_XCODE}s pack_verify=${T_PACK}s"
echo "[ios-pkg] SUCCESS: iOS/iPadOS thin-shell IPA verified by BF-ARCH-14"
