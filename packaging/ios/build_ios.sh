#!/usr/bin/env bash
set -euo pipefail

# BotFlow Phase 3 iOS / iPadOS universal IPA packager (BF-261 dual-stage gate).
# Supports:
#   --stage-only               Stage Payload/Runner.app + static checks + release-manifest.json
#   --stage-dir <dir>          Explicit staging root (default: <repo>/packaging/ios/.staging)
#   --out-dir <dir>            Output directory for .ipa (default: <repo>/packaging/ios/dist)
#   --version <ver>            Version string (default: 3.0.0)
#   --app-framework <dir>      Optional prebuilt App.framework directory
#   --export-options <plist>   Optional xcodebuild ExportOptions.plist for signed IPA
#   --skip-codesign            Build unsigned Flutter iOS bundle (--no-codesign)
#   --flutter-bin <path>       Path to flutter CLI (default: flutter)

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
IOS_RUNNER_DIR="${REPO_ROOT}/clients/portable/plat/ios/Runner"
PORTABLE_DIR="${REPO_ROOT}/clients/portable"
SPEC_FILE="${SCRIPT_DIR}/manifest.spec.json"
CHECK_ARCH="${REPO_ROOT}/tools/check_arch.py"

VERSION="3.0.0"
STAGE_ONLY=0
SKIP_CODESIGN=0
STAGE_DIR=""
OUT_DIR=""
APP_FRAMEWORK_SRC=""
EXPORT_OPTIONS_PLIST=""
ARCHIVE_PATH=""
FINGERPRINT_CACHE_DIR=""
FLUTTER_BIN="flutter"

abs_path() {
  python3 -c 'import os,sys; print(os.path.abspath(sys.argv[1]))' "$1"
}

usage() {
  cat <<'EOF'
Usage: build_ios.sh [options]
  --stage-only                 Stage Payload/Runner.app and verify manifests without full xcodebuild archive
  --stage-dir <dir>            Staging root directory
  --out-dir <dir>              Output directory for BotFlow-<ver>-ios.ipa
  --version <ver>              Release version (default: 3.0.0)
  --app-framework <dir>        Prebuilt App.framework directory
  --export-options <plist>     xcodebuild ExportOptions.plist for real device signing
  --archive-path <xcarchive>   Path to .xcarchive for xcodebuild -exportArchive
  --skip-codesign              Pass --no-codesign to flutter build ios
  --flutter-bin <path>         Flutter executable path (default: flutter)
  --fingerprint-cache <dir>    BF-709 layer fingerprint cache directory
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
    --stage-dir)
      STAGE_DIR="$2"
      shift 2
      ;;
    --out-dir)
      OUT_DIR="$2"
      shift 2
      ;;
    --version)
      VERSION="$2"
      shift 2
      ;;
    --app-framework)
      APP_FRAMEWORK_SRC="$2"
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
    --flutter-bin)
      FLUTTER_BIN="$2"
      shift 2
      ;;
    --fingerprint-cache)
      FINGERPRINT_CACHE_DIR="$2"
      shift 2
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
if [[ -n "${APP_FRAMEWORK_SRC}" ]]; then
  APP_FRAMEWORK_SRC="$(abs_path "${APP_FRAMEWORK_SRC}")"
fi
if [[ -n "${EXPORT_OPTIONS_PLIST}" ]]; then
  EXPORT_OPTIONS_PLIST="$(abs_path "${EXPORT_OPTIONS_PLIST}")"
fi
if [[ -n "${ARCHIVE_PATH}" ]]; then
  ARCHIVE_PATH="$(abs_path "${ARCHIVE_PATH}")"
fi
INFO_PLIST_SRC="${IOS_RUNNER_DIR}/Info.plist"
H264_PLUGIN_SRC="${IOS_RUNNER_DIR}/Plugins/H264DecoderPlugin.swift"

echo "[ios-pkg] === Step 1: Validate Info.plist, iPadOS multi-window, VideoToolbox & Swift ==="

if [[ ! -f "${INFO_PLIST_SRC}" ]]; then
  echo "[ios-pkg] ERROR: missing ${INFO_PLIST_SRC}" >&2
  exit 1
fi

if command -v plutil >/dev/null 2>&1; then
  plutil -lint "${INFO_PLIST_SRC}" >/dev/null
fi

python3 - "${INFO_PLIST_SRC}" <<'PY'
import plistlib
import sys
from pathlib import Path

plist_path = Path(sys.argv[1])
with plist_path.open("rb") as f:
    data = plistlib.load(f)

errors = []
if data.get("UIRequiresFullScreen") is not False:
    errors.append("UIRequiresFullScreen must be false for iPadOS Split View / Slide Over")
manifest = data.get("UIApplicationSceneManifest") or {}
if manifest.get("UIApplicationSupportsMultipleScenes") is not True:
    errors.append("UIApplicationSupportsMultipleScenes must be true for iPadOS multi-window")
for perm in ("NSCameraUsageDescription", "NSLocalNetworkUsageDescription"):
    if not str(data.get(perm, "")).strip():
        errors.append(f"Missing required Info.plist key: {perm}")
ipad_orients = set(data.get("UISupportedInterfaceOrientations~ipad") or [])
required_orients = {
    "UIInterfaceOrientationPortrait",
    "UIInterfaceOrientationPortraitUpsideDown",
    "UIInterfaceOrientationLandscapeLeft",
    "UIInterfaceOrientationLandscapeRight",
}
if not required_orients.issubset(ipad_orients):
    errors.append(f"iPad orientations incomplete: {sorted(ipad_orients)}")

if errors:
    for err in errors:
        print(f"[ios-pkg] ERROR: {err}", file=sys.stderr)
    sys.exit(1)
print("[ios-pkg] Info.plist verified: UIRequiresFullScreen=false, MultiScenes=true, iPad 4-orientations OK")
PY

if [[ ! -f "${H264_PLUGIN_SRC}" ]]; then
  echo "[ios-pkg] ERROR: missing ${H264_PLUGIN_SRC}" >&2
  exit 1
fi

if ! grep -q "VideoToolbox" "${H264_PLUGIN_SRC}" || ! grep -q "VTDecompressionSession" "${H264_PLUGIN_SRC}"; then
  echo "[ios-pkg] ERROR: VideoToolbox / VTDecompressionSession symbols missing in H264DecoderPlugin.swift" >&2
  exit 1
fi
echo "[ios-pkg] VideoToolbox hardware decoder symbols verified in source"

if command -v swiftc >/dev/null 2>&1; then
  SWIFT_FILES=()
  while IFS= read -r f; do
    SWIFT_FILES+=("$f")
  done < <(find "${IOS_RUNNER_DIR}" -name '*.swift' | sort)
  if [[ ${#SWIFT_FILES[@]} -gt 0 ]]; then
    swiftc -parse "${SWIFT_FILES[@]}"
    echo "[ios-pkg] swiftc -parse passed (${#SWIFT_FILES[@]} Swift files)"
  fi
fi

python3 "${CHECK_ARCH}" --root "${REPO_ROOT}" --check-portable >/dev/null
echo "[ios-pkg] BF-ARCH portable isolation check passed"

echo "[ios-pkg] === Step 2: Stage Payload/Runner.app ==="
rm -rf "${STAGE_DIR}"
mkdir -p "${STAGE_DIR}/Payload/Runner.app/Frameworks" "${OUT_DIR}"
cp "${INFO_PLIST_SRC}" "${STAGE_DIR}/Payload/Runner.app/Info.plist"

if [[ "${STAGE_ONLY}" -eq 0 ]]; then
  if ! command -v "${FLUTTER_BIN}" >/dev/null 2>&1; then
    echo "[ios-pkg] ERROR: flutter CLI not found (${FLUTTER_BIN}); use --stage-only or install Flutter SDK" >&2
    exit 1
  fi
  echo "[ios-pkg] Building Flutter iOS release bundle..."
  FLUTTER_ARGS=(build ios --release --build-name="${VERSION}")
  if [[ "${SKIP_CODESIGN}" -eq 1 ]]; then
    FLUTTER_ARGS+=(--no-codesign)
  fi
  (cd "${PORTABLE_DIR}" && "${FLUTTER_BIN}" "${FLUTTER_ARGS[@]}")

  BUILT_APP="${PORTABLE_DIR}/build/ios/iphoneos/Runner.app"
  if [[ ! -d "${BUILT_APP}" ]]; then
    echo "[ios-pkg] ERROR: Flutter build did not produce ${BUILT_APP}" >&2
    exit 1
  fi
  rm -rf "${STAGE_DIR}/Payload/Runner.app"
  cp -R "${BUILT_APP}" "${STAGE_DIR}/Payload/Runner.app"
  cp "${INFO_PLIST_SRC}" "${STAGE_DIR}/Payload/Runner.app/Info.plist"
fi

if [[ -n "${APP_FRAMEWORK_SRC}" ]]; then
  if [[ ! -d "${APP_FRAMEWORK_SRC}" ]]; then
    echo "[ios-pkg] ERROR: --app-framework path not found: ${APP_FRAMEWORK_SRC}" >&2
    exit 1
  fi
  rm -rf "${STAGE_DIR}/Payload/Runner.app/Frameworks/App.framework"
  cp -R "${APP_FRAMEWORK_SRC}" "${STAGE_DIR}/Payload/Runner.app/Frameworks/App.framework"
fi

APP_BIN="${STAGE_DIR}/Payload/Runner.app/Frameworks/App.framework/App"
if [[ -f "${APP_BIN}" ]] && command -v lipo >/dev/null 2>&1; then
  ARCH_INFO="$(lipo -info "${APP_BIN}")"
  echo "[ios-pkg] lipo -info App.framework/App: ${ARCH_INFO}"
  if [[ "${ARCH_INFO}" != *"arm64"* ]]; then
    echo "[ios-pkg] ERROR: App.framework/App is not arm64: ${ARCH_INFO}" >&2
    exit 1
  fi
fi

RUNNER_BIN="${STAGE_DIR}/Payload/Runner.app/Runner"
if [[ -f "${RUNNER_BIN}" ]] && command -v otool >/dev/null 2>&1; then
  if ! otool -L "${RUNNER_BIN}" | grep -q "VideoToolbox"; then
    echo "[ios-pkg] ERROR: Runner binary does not link VideoToolbox.framework" >&2
    exit 1
  fi
  echo "[ios-pkg] otool -L verified VideoToolbox linkage in Runner"
fi

echo "[ios-pkg] === Step 3: Generate Payload/Runner.app/release-manifest.json (SHA-256) ==="
MANIFEST_OUT="${STAGE_DIR}/Payload/Runner.app/release-manifest.json"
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

files_map = {}
for fpath in sorted(stage_dir.rglob("*")):
    if not fpath.is_file():
        continue
    if fpath.resolve() == manifest_out:
        continue
    rel = fpath.relative_to(stage_dir).as_posix()
    h = hashlib.sha256()
    with fpath.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    files_map[rel] = h.hexdigest()

payload = {
    "platform": "ios-arm64",
    "version": version,
    "git_sha": git_sha,
    "generated_at_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    "files": files_map,
}
manifest_out.parent.mkdir(parents=True, exist_ok=True)
manifest_out.write_text(json.dumps(payload, indent=2, sort_keys=True) + "\n", encoding="utf-8")
print(f"[ios-pkg] Wrote {manifest_out} ({len(files_map)} entries)")
PY

if [[ "${STAGE_ONLY}" -eq 1 ]]; then
  echo "[ios-pkg] --stage-only complete at ${STAGE_DIR}"
  if [[ -f "${APP_BIN}" ]]; then
    python3 "${CHECK_ARCH}" --root "${REPO_ROOT}" --check-packaging ios --staging-dir "${STAGE_DIR}" --artifact "${STAGE_DIR}"
  else
    echo "[ios-pkg] INFO: App.framework not supplied in --stage-only mode; skipping strict Stage 1/2 binary gate."
    echo "[ios-pkg] INFO: Pass --app-framework <dir> or run full iOS build for strict BF-ARCH-14 IPA check."
  fi
  exit 0
fi

echo "[ios-pkg] === Step 4: Package IPA & Run BF-ARCH-14 Dual-Stage Gate ==="
IPA_PATH="${OUT_DIR}/BotFlow-${VERSION}-ios.ipa"
rm -f "${IPA_PATH}"

if [[ -n "${EXPORT_OPTIONS_PLIST}" && "${SKIP_CODESIGN}" -eq 0 ]]; then
  if ! command -v xcodebuild >/dev/null 2>&1; then
    echo "[ios-pkg] ERROR: xcodebuild required when --export-options is specified" >&2
    exit 1
  fi
  if [[ ! -f "${EXPORT_OPTIONS_PLIST}" ]]; then
    echo "[ios-pkg] ERROR: --export-options plist not found: ${EXPORT_OPTIONS_PLIST}" >&2
    exit 1
  fi
  ARCHIVE_PATH="${ARCHIVE_PATH:-${PORTABLE_DIR}/build/ios/archive/Runner.xcarchive}"
  if [[ ! -d "${ARCHIVE_PATH}" ]]; then
    echo "[ios-pkg] ERROR: .xcarchive not found at ${ARCHIVE_PATH}; run xcodebuild archive or pass --archive-path <xcarchive>" >&2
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
  (cd "${STAGE_DIR}" && zip -r -y -q "${IPA_PATH}" Payload)
  echo "[ios-pkg] Built IPA: ${IPA_PATH}"
fi

python3 "${CHECK_ARCH}" --root "${REPO_ROOT}" --check-packaging ios \
  --staging-dir "${STAGE_DIR}" \
  --artifact "${IPA_PATH}"

echo "[ios-pkg] SUCCESS: iOS/iPadOS IPA verified by BF-ARCH-14"
