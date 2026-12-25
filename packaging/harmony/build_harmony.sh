#!/usr/bin/env bash
# BotFlow Phase 3 HarmonyOS NEXT (ohos-arm64) packaging script & BF-261 dual-stage gate.
# Supports phone + tablet unified HAP (`BotFlow-<ver>-harmony.hap`).
#
# Signature integrity guarantee (P0-2):
#   NEVER unpacks a signed `.hap`, injects files, and re-zips without re-signing.
#   In full release builds, `resources/rawfile/release-manifest.json` is written into
#   `ohos/entry/src/main/resources/rawfile/` BEFORE hvigorw signs the release HAP
#   (or, if `--resign-hap` post-injection is requested, `hap-sign-tool` is mandatory
#   and missing signing tools abort the build rather than emitting a broken signature).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
SPEC_PATH="${SCRIPT_DIR}/manifest.spec.json"
HARMONY_DIR="${REPO_ROOT}/clients/portable/plat/harmony"
OHOS_DIR="${HARMONY_DIR}/ohos"
RAWFILE_MANIFEST_PATH="${OHOS_DIR}/entry/src/main/resources/rawfile/release-manifest.json"
PORTABLE_DIR="${REPO_ROOT}/clients/portable"
CHECK_ARCH="${REPO_ROOT}/tools/check_arch.py"

VERSION="3.0.0"
BUILD_NUMBER="1"
STAGE_ONLY=0
RESIGN_HAP=0
STAGING_DIR=""
OUT_DIR="${SCRIPT_DIR}/dist"
ARTIFACT_HAP=""

usage() {
  cat <<'EOF'
Usage: build_harmony.sh [options]

Options:
  --stage-only            Validate ArkTS bridges/permissions, generate release-manifest.json
                          from an existing staging directory, build/verify unsigned staging HAP
                          archive, and skip invoking flutter_ohos / hvigorw compilation.
  --staging-dir <dir>     Explicit staging directory (default: packaging/harmony/staging).
  --stage-dir <dir>       Alias for --staging-dir.
  --out-dir <dir>         Output directory for BotFlow-<ver>-harmony.hap (default: packaging/harmony/dist).
  --artifact <file>       Explicit Stage-2 .hap path for BF-ARCH-14 verification.
  --resign-hap            After injecting manifest into unsigned HAP, re-sign via hap-sign-tool
                          (fails hard if hap-sign-tool or signing env vars are absent).
  --version <ver>         Release version matching manifest.spec.json (default: 3.0.0).
  --build-number <num>    Build number passed to flutter_ohos (default: 1).
  -h, --help              Show this help message.
EOF
}

resolve_abs_path() {
  python3 -c 'import os, sys; print(os.path.abspath(sys.argv[1]))' "$1"
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --stage-only)
      STAGE_ONLY=1
      shift
      ;;
    --resign-hap)
      RESIGN_HAP=1
      shift
      ;;
    --staging-dir|--stage-dir)
      STAGING_DIR="$2"
      shift 2
      ;;
    --out-dir)
      OUT_DIR="$2"
      shift 2
      ;;
    --artifact)
      ARTIFACT_HAP="$2"
      shift 2
      ;;
    --version)
      VERSION="$2"
      shift 2
      ;;
    --build-number)
      BUILD_NUMBER="$2"
      shift 2
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "[ERROR] Unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

if [[ -z "${STAGING_DIR}" ]]; then
  STAGING_DIR="${SCRIPT_DIR}/staging"
fi
STAGING_DIR="$(resolve_abs_path "${STAGING_DIR}")"
OUT_DIR="$(resolve_abs_path "${OUT_DIR}")"

if [[ -z "${ARTIFACT_HAP}" ]]; then
  ARTIFACT_HAP="${OUT_DIR}/BotFlow-${VERSION}-harmony.hap"
else
  ARTIFACT_HAP="$(resolve_abs_path "${ARTIFACT_HAP}")"
fi

log() {
  printf '[build_harmony] %s\n' "$*"
}

die() {
  printf '[build_harmony][ERROR] %s\n' "$*" >&2
  exit 1
}

# ---------------------------------------------------------------------------
# Step 1: Scan 5 HarmonyOS native channel registrations, 4 minimal permissions,
#         and AUD-15 isolation boundary.
# ---------------------------------------------------------------------------
verify_native_channels() {
  log "Scanning 5 HarmonyOS native bridge channels & minimal permissions..."
  python3 - "${HARMONY_DIR}" <<'PY'
import json
import re
import sys
from pathlib import Path

harmony_dir = Path(sys.argv[1])
ets_dir = harmony_dir / "ohos/entry/src/main/ets"
plugins_dir = ets_dir / "plugins"
entry_ability = ets_dir / "entryability/EntryAbility.ets"
module_json5 = harmony_dir / "ohos/entry/src/main/module.json5"
napi_cpp = harmony_dir / "ohos/entry/src/main/cpp/h264_ohos_napi.cpp"

required_channels = {
    "QrScannerPlugin.ets": ["botflow.native/qr_scanner", "ERR_PERM_DENIED", "startScanForResult"],
    "H264DecoderPlugin.ets": ["botflow.native/h264_decoder", "registerTexture", "decodeFrame"],
    "LifecyclePrivacyPlugin.ets": [
        "botflow.native/lifecycle_privacy",
        "botflow.native/lifecycle_privacy/events",
        "setWindowPrivacyMode",
        "requestSuspendDelay",
    ],
    "SecureStoragePlugin.ets": [
        "botflow.native/secure_storage",
        "botflow_master_aes256",
        "generateKeyItem",
    ],
    "NetworkTypePlugin.ets": [
        "botflow.native/network_type",
        "getNetCapabilities",
        "BEARER_CELLULAR",
    ],
}

errors = []
for fname, tokens in required_channels.items():
    fpath = plugins_dir / fname
    if not fpath.is_file():
        errors.append(f"Missing plugin file: {fpath}")
        continue
    text = fpath.read_text(encoding="utf-8")
    for tok in tokens:
        if tok not in text:
            errors.append(f"{fname} missing required symbol '{tok}'")

if not entry_ability.is_file():
    errors.append(f"Missing EntryAbility.ets: {entry_ability}")
else:
    ea_text = entry_ability.read_text(encoding="utf-8")
    for cls in [
        "QrScannerPlugin",
        "H264DecoderPlugin",
        "LifecyclePrivacyPlugin",
        "SecureStoragePlugin",
        "NetworkTypePlugin",
        "attachWindowStage",
    ]:
        if cls not in ea_text:
            errors.append(f"EntryAbility.ets missing registration/wiring for '{cls}'")

if not napi_cpp.is_file():
    errors.append(f"Missing N-API decoder source: {napi_cpp}")
else:
    cpp_text = napi_cpp.read_text(encoding="utf-8")
    for sym in [
        "OH_VideoDecoder_CreateByMime",
        "OH_AVCODEC_MIMETYPE_VIDEO_AVC",
        "OH_MD_KEY_VIDEO_ENABLE_LOW_LATENCY",
    ]:
        if sym not in cpp_text:
            errors.append(f"h264_ohos_napi.cpp missing AVCodecKit symbol '{sym}'")

if not module_json5.is_file():
    errors.append(f"Missing module.json5: {module_json5}")
else:
    mod_data = json.loads(module_json5.read_text(encoding="utf-8"))
    mod = mod_data.get("module", {})
    dev_types = set(mod.get("deviceTypes", []))
    if dev_types != {"phone", "tablet"}:
        errors.append(f"module.json5 deviceTypes must be ['phone', 'tablet'], got {sorted(dev_types)}")
    perms = {p.get("name") for p in mod.get("requestPermissions", [])}
    expected_perms = {
        "ohos.permission.INTERNET",
        "ohos.permission.GET_NETWORK_INFO",
        "ohos.permission.CAMERA",
        "ohos.permission.KEEP_BACKGROUND_RUNNING",
    }
    if perms != expected_perms:
        errors.append(f"module.json5 permissions drift: got {sorted(perms)}, expected {sorted(expected_perms)}")

# Enforce AUD-15 isolation inside HarmonyOS sources
for src_file in harmony_dir.rglob("*"):
    if src_file.suffix.lower() in {".ets", ".ts", ".cpp", ".h"} and src_file.is_file():
        content = src_file.read_text(encoding="utf-8", errors="ignore")
        if re.search(r"tool\.cu\.lease\.release|\b5665\b", content):
            errors.append(f"AUD-15 violation in {src_file}: forbidden lease release reference")

if errors:
    for e in errors:
        print(f"[FAIL] {e}", file=sys.stderr)
    sys.exit(1)

print("[OK] All 5 HarmonyOS native channels, AVCodec N-API, 4 permissions, and AUD-15 checks passed.")
PY
}

# ---------------------------------------------------------------------------
# Step 2: Check HarmonyOS toolchain (OHOS_SDK_HOME / flutter_ohos / hvigorw)
# ---------------------------------------------------------------------------
check_toolchain() {
  local sdk_home="${OHOS_SDK_HOME:-${DEVECO_SDK_HOME:-${HOS_SDK_HOME:-}}}"
  if [[ -z "${sdk_home}" ]]; then
    die "OHOS_SDK_HOME (or DEVECO_SDK_HOME / HOS_SDK_HOME) is not set. Export HarmonyOS API 12+ SDK path or pass --stage-only."
  fi
  if [[ ! -d "${sdk_home}" ]]; then
    die "HarmonyOS SDK directory does not exist: ${sdk_home}"
  fi

  local flutter_bin="${FLUTTER_OHOS_BIN:-$(command -v flutter_ohos || true)}"
  if [[ -z "${flutter_bin}" ]]; then
    die "flutter_ohos not found in PATH (or set FLUTTER_OHOS_BIN to OpenHarmony-SIG flutter_flutter binary)."
  fi

  local hvigor_bin="${HVIGORW_BIN:-}"
  if [[ -z "${hvigor_bin}" ]]; then
    if [[ -x "${OHOS_DIR}/hvigorw" ]]; then
      hvigor_bin="${OHOS_DIR}/hvigorw"
    else
      hvigor_bin="$(command -v hvigorw || true)"
    fi
  fi
  if [[ -z "${hvigor_bin}" ]]; then
    die "hvigorw not found in ${OHOS_DIR}/hvigorw or PATH (or set HVIGORW_BIN)."
  fi

  log "Toolchain verified: SDK=${sdk_home}, flutter_ohos=${flutter_bin}, hvigorw=${hvigor_bin}"
  SDK_HOME_RESOLVED="${sdk_home}"
  FLUTTER_OHOS_CMD="${flutter_bin}"
  HVIGORW_CMD="${hvigor_bin}"
}

extract_hap_to_dir() {
  local hap_file="$1"
  local dst_dir="$2"
  rm -rf "${dst_dir}"
  mkdir -p "${dst_dir}"
  python3 - "${hap_file}" "${dst_dir}" <<'PY'
import sys
import zipfile
from pathlib import Path

hap_path = Path(sys.argv[1])
dst_dir = Path(sys.argv[2])
with zipfile.ZipFile(hap_path, "r") as zf:
    zf.extractall(dst_dir)
PY
}

generate_release_manifest() {
  local src_dir="$1"
  local out_file="$2"
  [[ -d "${src_dir}" ]] || die "Staging directory not found: ${src_dir}"
  log "Generating release-manifest.json (SHA-256) -> ${out_file}"
  python3 - "${SPEC_PATH}" "${src_dir}" "${out_file}" "${VERSION}" <<'PY'
import hashlib
import json
import sys
from datetime import datetime, timezone
from pathlib import Path

spec_path = Path(sys.argv[1])
src_dir = Path(sys.argv[2])
out_path = Path(sys.argv[3])
version = sys.argv[4]

spec = json.loads(spec_path.read_text(encoding="utf-8"))
files_map = {}
missing = []

for entry in spec.get("required_entries", []):
    rel_path = entry["path"]
    target = src_dir / rel_path
    if not target.is_file():
        missing.append(rel_path)
        continue
    h = hashlib.sha256()
    with target.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    files_map[rel_path] = h.hexdigest()

if missing:
    print(f"[ERROR] Missing required entries in '{src_dir}': {missing}", file=sys.stderr)
    sys.exit(1)

manifest = {
    "platform": spec.get("platform", "harmony-arm64"),
    "version": version,
    "generated_at": datetime.now(timezone.utc).isoformat(),
    "files": files_map,
}
out_path.parent.mkdir(parents=True, exist_ok=True)
out_path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
print(f"[OK] Wrote {out_path} ({len(files_map)} entries).")
PY
}

find_hap_sign_tool() {
  if [[ -n "${HAP_SIGN_TOOL_JAR:-}" && -f "${HAP_SIGN_TOOL_JAR}" ]]; then
    printf '%s\n' "${HAP_SIGN_TOOL_JAR}"
    return 0
  fi
  local found=""
  if [[ -n "${SDK_HOME_RESOLVED:-}" ]]; then
    found="$(find "${SDK_HOME_RESOLVED}" -name "hap-sign-tool.jar" -type f 2>/dev/null | head -n 1 || true)"
  fi
  if [[ -n "${found}" ]]; then
    printf '%s\n' "${found}"
    return 0
  fi
  return 1
}

resign_hap_strict() {
  local unsigned_hap="$1"
  local signed_out="$2"
  local sign_jar
  if ! sign_jar="$(find_hap_sign_tool)"; then
    die "hap-sign-tool.jar not found (set HAP_SIGN_TOOL_JAR or install HarmonyOS SDK toolchains). Refusing to emit an unsigned/tampered HAP."
  fi
  for req_var in OHOS_KEYSTORE_FILE OHOS_KEY_ALIAS OHOS_STORE_PASS OHOS_KEY_PASS OHOS_PROFILE_FILE OHOS_CERT_FILE; do
    if [[ -z "${!req_var:-}" ]]; then
      die "Missing signing env var '${req_var}' required by hap-sign-tool. Refusing to emit broken-signature HAP."
    fi
  done
  log "Signing HAP via hap-sign-tool: ${signed_out}"
  java -jar "${sign_jar}" sign-app \
    -keyAlias "${OHOS_KEY_ALIAS}" \
    -signAlg SHA256withECDSA \
    -mode localSign \
    -appCertFile "${OHOS_CERT_FILE}" \
    -profileFile "${OHOS_PROFILE_FILE}" \
    -inFile "${unsigned_hap}" \
    -keystoreFile "${OHOS_KEYSTORE_FILE}" \
    -outFile "${signed_out}" \
    -keyPwd "${OHOS_KEY_PASS}" \
    -keystorePwd "${OHOS_STORE_PASS}" \
    -signCode 1
}

# ---------------------------------------------------------------------------
# Step 3: Build signed release HAP cleanly (manifest embedded BEFORE signing)
# ---------------------------------------------------------------------------
build_release_hap() {
  local out_dir_hap="${OHOS_DIR}/entry/build/default/outputs/default"
  local signed_hap="${out_dir_hap}/entry-default-signed.hap"
  local unsigned_hap="${out_dir_hap}/entry-default-unsigned.hap"

  # Pass 1: Compile Flutter AOT + ArkTS + AVCodec N-API so all required binaries exist
  log "Pass 1/2: Compiling HarmonyOS NEXT release payload (${VERSION}+${BUILD_NUMBER})..."
  (
    cd "${PORTABLE_DIR}"
    "${FLUTTER_OHOS_CMD}" build hap --release \
      --target-platform ohos-arm64 \
      --build-name="${VERSION}" \
      --build-number="${BUILD_NUMBER}"
  )

  local first_hap=""
  if [[ -f "${unsigned_hap}" ]]; then
    first_hap="${unsigned_hap}"
  elif [[ -f "${signed_hap}" ]]; then
    first_hap="${signed_hap}"
  else
    die "flutter_ohos build finished but no .hap found under ${out_dir_hap}"
  fi

  extract_hap_to_dir "${first_hap}" "${STAGING_DIR}"

  # Write release-manifest.json into ohos rawfile BEFORE final hvigorw assembly & signing
  # so hvigorw packages and signs the HAP cleanly without post-hoc tampering.
  generate_release_manifest "${STAGING_DIR}" "${RAWFILE_MANIFEST_PATH}"

  if [[ "${RESIGN_HAP}" -eq 1 ]]; then
    # Explicit post-injection path: pack unsigned staging + mandatory hap-sign-tool re-sign
    cp "${RAWFILE_MANIFEST_PATH}" "${STAGING_DIR}/resources/rawfile/release-manifest.json"
    local tmp_unsigned="${OUT_DIR}/BotFlow-${VERSION}-harmony-unsigned.hap"
    mkdir -p "${OUT_DIR}"
    python3 - "${STAGING_DIR}" "${tmp_unsigned}" <<'PY'
import sys
import zipfile
from pathlib import Path

staging_dir = Path(sys.argv[1])
hap_out = Path(sys.argv[2])
with zipfile.ZipFile(hap_out, "w", compression=zipfile.ZIP_DEFLATED) as zf:
    for p in sorted(staging_dir.rglob("*")):
        if p.is_file():
            zf.write(p, p.relative_to(staging_dir).as_posix())
PY
    resign_hap_strict "${tmp_unsigned}" "${ARTIFACT_HAP}"
    rm -f "${tmp_unsigned}"
  else
    # Preferred clean path: re-assemble & sign via hvigorw with rawfile/release-manifest.json in place
    log "Pass 2/2: Assembling and signing final release HAP with embedded release-manifest.json..."
    (
      cd "${OHOS_DIR}"
      "${HVIGORW_CMD}" assembleHap --mode module -p product=default -p buildMode=release --no-daemon
    )
    if [[ ! -f "${signed_hap}" ]]; then
      die "Signed release HAP not produced at '${signed_hap}'. Configure HarmonyOS release signingConfigs or use --resign-hap with hap-sign-tool."
    fi
    mkdir -p "$(dirname "${ARTIFACT_HAP}")"
    cp -f "${signed_hap}" "${ARTIFACT_HAP}"
    # Refresh staging directory from the authentic signed HAP for BF-ARCH-14 dual-stage verification
    extract_hap_to_dir "${ARTIFACT_HAP}" "${STAGING_DIR}"
  fi
}

# ---------------------------------------------------------------------------
# Step 4: Stage-only archive assembly & BF-ARCH-14 dual-stage verification
# ---------------------------------------------------------------------------
package_stage_only_and_verify() {
  generate_release_manifest "${STAGING_DIR}" "${STAGING_DIR}/resources/rawfile/release-manifest.json"
  mkdir -p "$(dirname "${ARTIFACT_HAP}")"
  log "Packing unsigned stage-only verification archive into ${ARTIFACT_HAP}..."
  python3 - "${STAGING_DIR}" "${ARTIFACT_HAP}" <<'PY'
import sys
import zipfile
from pathlib import Path

staging_dir = Path(sys.argv[1])
hap_out = Path(sys.argv[2])
with zipfile.ZipFile(hap_out, "w", compression=zipfile.ZIP_DEFLATED) as zf:
    for p in sorted(staging_dir.rglob("*")):
        if p.is_file():
            zf.write(p, p.relative_to(staging_dir).as_posix())
print(f"[OK] Packed stage-only HAP archive: {hap_out}")
PY
}

verify_bf_arch_14() {
  log "Running BF-ARCH-14 dual-stage packaging gate (--check-packaging harmony)..."
  if ! python3 "${CHECK_ARCH}" \
      --root "${REPO_ROOT}" \
      --check-packaging harmony \
      --staging-dir "${STAGING_DIR}" \
      --artifact "${ARTIFACT_HAP}"; then
    rm -f "${ARTIFACT_HAP}"
    die "BF-ARCH-14 packaging verification FAILED; removed broken HAP artifact."
  fi
  log "HarmonyOS NEXT package verified PASS: ${ARTIFACT_HAP}"
}

main() {
  verify_native_channels
  if [[ "${STAGE_ONLY}" -eq 0 ]]; then
    check_toolchain
    build_release_hap
  else
    log "--stage-only active: skipping flutter_ohos/hvigorw compilation (unsigned verification mode)."
    package_stage_only_and_verify
  fi
  verify_bf_arch_14
}

main
