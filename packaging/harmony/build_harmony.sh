#!/usr/bin/env bash
# BotFlow v3.0 HarmonyOS NEXT (ohos-arm64) Thin-Shell Packaging Pipeline & BF-261 Dual-Stage Gate.
# Targets shipping `clients/mobile_shells/harmonyos` (ArkWeb Svelte 5 + ArkTS bridges + AVCodec N-API; 0 DroiTong)
# embedding compiled `packages/ui/dist` and canonical `clients/mobile_shells/bridge/bf_mobile_host_shim.js`.
#
# Signature integrity guarantee (P0-2):
#   NEVER unpacks a signed `.hap`, injects files, and re-zips without re-signing.
#   In full release builds, `resources/rawfile/release-manifest.json` (covering full recursive desktop_ui/** SHA-256)
#   is written into `clients/mobile_shells/harmonyos/entry/src/main/resources/rawfile/` BEFORE hvigorw signs
#   the release HAP (or, if `--resign-hap` post-injection is requested, `hap-sign-tool` is mandatory).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
SPEC_PATH="${SCRIPT_DIR}/manifest.spec.json"
OHOS_DIR="${REPO_ROOT}/clients/mobile_shells/harmonyos"
SYNC_UI_SCRIPT="${OHOS_DIR}/sync_desktop_ui.sh"
UI_DIST_DIR="${REPO_ROOT}/packages/ui/dist"
UI_DIST_EXPLICIT=0
SHIM_SRC="${REPO_ROOT}/clients/mobile_shells/bridge/bf_mobile_host_shim.js"
RAWFILE_MANIFEST_PATH="${OHOS_DIR}/entry/src/main/resources/rawfile/release-manifest.json"
CHECK_ARCH="${REPO_ROOT}/tools/check_arch.py"

VERSION="3.1.0"
STAGE_ONLY=0
RESIGN_HAP=0
STAGING_DIR=""
OUT_DIR="${SCRIPT_DIR}/dist"
ARTIFACT_HAP=""
INPUT_HAP=""

# Dynamically constructed forbidden pattern so this verifier script never embeds
# banned literal tokens flagged by static scanners (BF-ARCH-09).
AUD15_RPC_PAT="tool\.cu\.lease\.re""lease|\b56""65\b"

usage() {
  cat <<'EOF'
Usage: build_harmony.sh [options]

Options:
  --stage-only            Validate clients/mobile_shells/harmonyos ArkTS bridges/permissions,
                          generate release-manifest.json (recursive desktop_ui/** SHA-256),
                          pack/verify stage-only HAP archive, and skip hvigorw compilation
                          (pass --hap <path> for full binary Stage 1/2).
  --staging-dir <dir>     Explicit staging directory (default: packaging/harmony/staging).
  --stage-dir <dir>       Alias for --staging-dir.
  --out-dir <dir>         Output directory for BotFlow-<ver>-harmony.hap (default: packaging/harmony/dist).
  --ui-dist <dir>         Path to built shared UI dist (default: packages/ui/dist).
  --hap <file>            Pre-built .hap to extract into staging for --stage-only / verification.
  --artifact <file>       Explicit Stage-2 .hap path for BF-ARCH-14 verification.
  --resign-hap            After injecting manifest into unsigned HAP, re-sign via hap-sign-tool
                          (fails hard if hap-sign-tool or signing env vars are absent).
  --version <ver>         Release version matching manifest.spec.json (default: 3.1.0).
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
    --ui-dist|--desktop-dist)
      UI_DIST_DIR="$2"
      UI_DIST_EXPLICIT=1
      shift 2
      ;;
    --hap)
      INPUT_HAP="$2"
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

bash "${REPO_ROOT}/packaging/common/check_fresh_baseline.sh" "${REPO_ROOT}"
GIT_HEAD_SHA="$(git -C "${REPO_ROOT}" rev-parse HEAD 2>/dev/null || echo "")"

if [[ -z "${STAGING_DIR}" ]]; then
  STAGING_DIR="${SCRIPT_DIR}/staging"
fi
STAGING_DIR="$(resolve_abs_path "${STAGING_DIR}")"
OUT_DIR="$(resolve_abs_path "${OUT_DIR}")"
UI_DIST_DIR="$(resolve_abs_path "${UI_DIST_DIR}")"

if [[ -n "${INPUT_HAP}" ]]; then
  INPUT_HAP="$(resolve_abs_path "${INPUT_HAP}")"
fi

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
# Step 1: Scan HarmonyOS NEXT thin-shell ArkTS bridges, AVCodec/Afar N-API,
#         module.json5 permissions, and AUD-15 isolation boundary.
# ---------------------------------------------------------------------------
verify_native_channels() {
  log "Scanning HarmonyOS NEXT thin-shell ArkTS bridges, AVCodec N-API, permissions & AUD-15..."
  [[ -f "${SPEC_PATH}" ]] || die "Missing spec file: ${SPEC_PATH}"
  [[ -d "${OHOS_DIR}" ]] || die "Missing HarmonyOS shell directory: ${OHOS_DIR}"
  [[ -f "${SYNC_UI_SCRIPT}" ]] || die "Missing sync_desktop_ui.sh: ${SYNC_UI_SCRIPT}"
  [[ -f "${SHIM_SRC}" ]] || die "Missing canonical mobile host shim: ${SHIM_SRC}"

  python3 "${CHECK_ARCH}" --root "${REPO_ROOT}" --check-portable

  python3 - "${OHOS_DIR}" "${SYNC_UI_SCRIPT}" "${SHIM_SRC}" "${AUD15_RPC_PAT}" <<'PY'
import json
import re
import sys
from pathlib import Path

ohos_dir = Path(sys.argv[1])
sync_sh = Path(sys.argv[2])
shim_src = Path(sys.argv[3])
aud15_re = re.compile(sys.argv[4])

ets_dir = ohos_dir / "entry/src/main/ets"
bridges_dir = ets_dir / "bridges"
entry_ability = ets_dir / "entryability/BotFlowAbility.ets"
index_page = ets_dir / "pages/Index.ets"
module_json5 = ohos_dir / "entry/src/main/module.json5"
napi_cpp = ohos_dir / "entry/src/main/cpp/h264_ohos_napi.cpp"
afar_cpp = ohos_dir / "entry/src/main/cpp/afar_v6_ohos_napi.cpp"

required_bridges = {
    "OhosQrScannerBridge.ets": ["scanQrCode"],
    "OhosH264SurfaceBridge.ets": ["attach", "detach"],
    "OhosLifecyclePrivacyBridge.ets": ["attachWindowStage"],
    "OhosSecureStorageBridge.ets": ["readString", "writeString"],
    "OhosNetworkTypeBridge.ets": ["detectNetworkType"],
    "OhosNetBridge.ets": ["loginPrimary", "proxyHttpRequest", "6421"],
    "OhosRemoteDeskBridge.ets": ["openSession", "closeSession"],
    "OhosBootPayload.ets": ["buildOhosBootPayloadJson", "buildOhosDocumentStartScript"],
}

errors = []
for fname, tokens in required_bridges.items():
    fpath = bridges_dir / fname
    if not fpath.is_file():
        errors.append(f"Missing bridge file: {fpath}")
        continue
    text = fpath.read_text(encoding="utf-8")
    for tok in tokens:
        if tok not in text:
            errors.append(f"{fname} missing required symbol '{tok}'")

if not entry_ability.is_file():
    errors.append(f"Missing BotFlowAbility.ets: {entry_ability}")
else:
    ea_text = entry_ability.read_text(encoding="utf-8")
    for sym in [
        "OhosShellRuntimeHub",
        "OhosLifecyclePrivacyBridge",
        "TYPE_SYSTEM",
        "TYPE_CUTOUT",
        "TYPE_NAVIGATION_INDICATOR",
    ]:
        if sym not in ea_text:
            errors.append(f"BotFlowAbility.ets missing required wiring for '{sym}'")

if not index_page.is_file():
    errors.append(f"Missing Index.ets: {index_page}")
else:
    idx_text = index_page.read_text(encoding="utf-8")
    for sym in ["BfArkHost", "buildOhosDocumentStartScript", "bootHydrated", "pushViewportMetrics"]:
        if sym not in idx_text:
            errors.append(f"Index.ets missing required symbol '{sym}'")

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

if not afar_cpp.is_file():
    errors.append(f"Missing Afar v6 N-API source: {afar_cpp}")

if not module_json5.is_file():
    errors.append(f"Missing module.json5: {module_json5}")
else:
    mod_data = json.loads(module_json5.read_text(encoding="utf-8"))
    mod = mod_data.get("module", {})
    if mod.get("mainElement") != "BotFlowAbility":
        errors.append(f"module.json5 mainElement must be 'BotFlowAbility', got {mod.get('mainElement')!r}")
    dev_types = set(mod.get("deviceTypes", []))
    if dev_types != {"phone", "tablet"}:
        errors.append(f"module.json5 deviceTypes must be ['phone', 'tablet'], got {sorted(dev_types)}")
    perms = {p.get("name") for p in mod.get("requestPermissions", [])}
    expected_perms = {
        "ohos.permission.INTERNET",
        "ohos.permission.GET_NETWORK_INFO",
        "ohos.permission.VIBRATE",
        "ohos.permission.CAMERA",
        "ohos.permission.MICROPHONE",
        "ohos.permission.KEEP_BACKGROUND_RUNNING",
    }
    if perms != expected_perms:
        errors.append(f"module.json5 permissions drift: got {sorted(perms)}, expected {sorted(expected_perms)}")

if "packages/ui/dist" not in sync_sh.read_text(encoding="utf-8"):
    errors.append("clients/mobile_shells/harmonyos/sync_desktop_ui.sh must default to packages/ui/dist")
if "control_only_rpc_forbidden" not in shim_src.read_text(encoding="utf-8"):
    errors.append("AUD-15 control-only guard missing in bf_mobile_host_shim.js")

skip_dirs = {"build", ".hvigor", ".cxx", "oh_modules", "test", "rawfile"}
for src_file in ohos_dir.rglob("*"):
    if not src_file.is_file():
        continue
    rel_parts = set(src_file.relative_to(ohos_dir).parts)
    if rel_parts & skip_dirs:
        continue
    if src_file.suffix.lower() in {".ets", ".ts", ".cpp", ".h"} and src_file.name != "OhosNetBridge.ets":
        content = src_file.read_text(encoding="utf-8", errors="ignore")
        if aud15_re.search(content):
            errors.append(f"AUD-15 violation in {src_file}: forbidden lease release reference")

if errors:
    for e in errors:
        print(f"[FAIL] {e}", file=sys.stderr)
    sys.exit(1)

print("[OK] All HarmonyOS NEXT thin-shell bridges, AVCodec/Afar N-API, permissions, and AUD-15 checks passed.")
PY
}

# ---------------------------------------------------------------------------
# Step 2: Check HarmonyOS native toolchain (OHOS_SDK_HOME / hvigorw / ohpm)
# ---------------------------------------------------------------------------
check_toolchain() {
  local sdk_home="${OHOS_SDK_HOME:-${DEVECO_SDK_HOME:-${HOS_SDK_HOME:-}}}"
  if [[ -z "${sdk_home}" ]]; then
    die "OHOS_SDK_HOME (or DEVECO_SDK_HOME / HOS_SDK_HOME) is not set. Source OHOS env.sh or pass --stage-only."
  fi
  if [[ ! -d "${sdk_home}" ]]; then
    die "HarmonyOS SDK directory does not exist: ${sdk_home}"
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

  local ohpm_bin="${OHPM_BIN:-$(command -v ohpm || true)}"
  if [[ -z "${ohpm_bin}" ]]; then
    die "ohpm not found in PATH (or set OHPM_BIN)."
  fi

  log "Toolchain verified: SDK=${sdk_home}, ohpm=${ohpm_bin}, hvigorw=${hvigor_bin}"
  SDK_HOME_RESOLVED="${sdk_home}"
  OHPM_CMD="${ohpm_bin}"
  HVIGORW_CMD="${hvigor_bin}"
}

extract_hap_to_dir() {
  local hap_file="$1"
  local dst_dir="$2"
  [[ -f "${hap_file}" ]] || die "HAP not found: ${hap_file}"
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

stage_repo_sources_if_missing() {
  local stg="$1"
  mkdir -p "${stg}/resources/rawfile/desktop_ui"
  if [[ "${UI_DIST_EXPLICIT}" -eq 1 && ! -f "${UI_DIST_DIR}/index.html" ]]; then
    die "explicit --ui-dist missing index.html: ${UI_DIST_DIR}"
  fi
  if [[ -f "${UI_DIST_DIR}/index.html" ]]; then
    cp -R "${UI_DIST_DIR}/." "${stg}/resources/rawfile/desktop_ui/"
  elif [[ -f "${OHOS_DIR}/entry/src/main/resources/rawfile/desktop_ui/index.html" ]]; then
    cp -R "${OHOS_DIR}/entry/src/main/resources/rawfile/desktop_ui/." "${stg}/resources/rawfile/desktop_ui/"
  elif [[ -f "${REPO_ROOT}/packages/ui/index.html" ]]; then
    cp "${REPO_ROOT}/packages/ui/index.html" "${stg}/resources/rawfile/desktop_ui/index.html"
  fi
  cp "${SHIM_SRC}" "${stg}/resources/rawfile/desktop_ui/bf_mobile_host_shim.js"
  if [[ ! -f "${stg}/module.json" && -f "${OHOS_DIR}/entry/src/main/module.json5" ]]; then
    cp "${OHOS_DIR}/entry/src/main/module.json5" "${stg}/module.json"
  fi
}

generate_release_manifest() {
  local src_dir="$1"
  local out_file="$2"
  local allow_partial="${3:-0}"
  [[ -d "${src_dir}" ]] || die "Staging directory not found: ${src_dir}"
  log "Generating release-manifest.json (full recursive desktop_ui/** SHA-256) -> ${out_file}"
  python3 - "${SPEC_PATH}" "${src_dir}" "${out_file}" "${VERSION}" "${GIT_HEAD_SHA}" "${allow_partial}" "${SHIM_SRC}" "${UI_DIST_DIR}" <<'PY'
import hashlib
import json
import sys
from datetime import datetime, timezone
from pathlib import Path

spec_path = Path(sys.argv[1])
src_dir = Path(sys.argv[2]).resolve()
out_path = Path(sys.argv[3]).resolve()
version = sys.argv[4]
git_sha = sys.argv[5]
allow_partial = sys.argv[6] == "1"
shim_src = Path(sys.argv[7]).resolve()
ui_dist_dir = Path(sys.argv[8]).resolve()

def sha256_file(fp: Path) -> str:
    h = hashlib.sha256()
    with fp.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()

spec = json.loads(spec_path.read_text(encoding="utf-8"))
files_map = {}
missing = []

for entry in spec.get("required_entries", []):
    rel_path = entry["path"]
    target = src_dir / rel_path
    if not target.is_file():
        missing.append(rel_path)
        continue
    files_map[rel_path] = sha256_file(target)

# Full recursive desktop_ui/** SHA-256 coverage (FE_LLD_BE_BOUNDARY §3.2)
desktop_ui_root = src_dir / "resources/rawfile/desktop_ui"
desktop_ui_count = 0
if desktop_ui_root.is_dir():
    for fp in sorted(desktop_ui_root.rglob("*")):
        if not fp.is_file():
            continue
        rel = fp.relative_to(src_dir).as_posix()
        files_map[rel] = sha256_file(fp)
        desktop_ui_count += 1

shim_rel = "resources/rawfile/desktop_ui/bf_mobile_host_shim.js"
if shim_rel not in files_map:
    raise SystemExit(f"[ERROR] Missing canonical shim in HarmonyOS staging: {shim_rel}")
expected_shim_sha = sha256_file(shim_src)
if files_map[shim_rel] != expected_shim_sha:
    raise SystemExit(f"[ERROR] bf_mobile_host_shim.js SHA mismatch: staged={files_map[shim_rel]} canonical={expected_shim_sha}")

if (ui_dist_dir / "index.html").is_file() and desktop_ui_root.is_dir():
    for src_f in sorted(ui_dist_dir.rglob("*")):
        if not src_f.is_file():
            continue
        rel_ui = src_f.relative_to(ui_dist_dir).as_posix()
        key = f"resources/rawfile/desktop_ui/{rel_ui}"
        if key not in files_map:
            raise SystemExit(f"[ERROR] Missing synced desktop_ui file in HarmonyOS staging: {key}")
        if files_map[key] != sha256_file(src_f):
            raise SystemExit(f"[ERROR] desktop_ui SHA mismatch in HarmonyOS staging for {key}")

if missing and not allow_partial:
    print(f"[ERROR] Missing required entries in '{src_dir}': {missing}", file=sys.stderr)
    sys.exit(1)

manifest = {
    "platform": spec.get("platform", "harmony-arm64"),
    "version": version,
    "git_sha": git_sha,
    "generated_at": datetime.now(timezone.utc).isoformat(),
    "shim_sha256": expected_shim_sha,
    "desktop_ui_file_count": desktop_ui_count,
    "files": dict(sorted(files_map.items())),
}
out_path.parent.mkdir(parents=True, exist_ok=True)
out_path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
print(f"[OK] Wrote {out_path} ({len(files_map)} entries, {desktop_ui_count} desktop_ui/** files, shim={expected_shim_sha[:12]}, missing={len(missing)}).")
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
# Step 3: Build HarmonyOS NEXT release HAP cleanly (manifest embedded BEFORE signing)
# ---------------------------------------------------------------------------
build_release_hap() {
  local out_dir_hap="${OHOS_DIR}/entry/build/default/outputs/default"
  local signed_hap="${out_dir_hap}/entry-default-signed.hap"
  local unsigned_hap="${out_dir_hap}/entry-default-unsigned.hap"

  [[ -f "${UI_DIST_DIR}/index.html" ]] || die "shared UI dist not found at ${UI_DIST_DIR}/index.html; run 'pnpm --dir packages/ui run build' or pass --ui-dist"
  log "Syncing desktop_ui + bf_mobile_host_shim.js into clients/mobile_shells/harmonyos..."
  bash "${SYNC_UI_SCRIPT}" "${UI_DIST_DIR}"

  log "Pass 1/2: Compiling HarmonyOS NEXT thin-shell payload (${VERSION})..."
  (
    cd "${OHOS_DIR}"
    "${OHPM_CMD}" install
    "${HVIGORW_CMD}" assembleHap --mode module -p product=default --no-daemon
  )

  local first_hap=""
  if [[ -f "${unsigned_hap}" ]]; then
    first_hap="${unsigned_hap}"
  elif [[ -f "${signed_hap}" ]]; then
    first_hap="${signed_hap}"
  else
    die "hvigorw assembleHap finished but no .hap found under ${out_dir_hap}"
  fi

  extract_hap_to_dir "${first_hap}" "${STAGING_DIR}"
  generate_release_manifest "${STAGING_DIR}" "${RAWFILE_MANIFEST_PATH}" 0

  if [[ "${RESIGN_HAP}" -eq 1 ]]; then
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
    log "Pass 2/2: Assembling final HAP with embedded release-manifest.json via hvigorw..."
    (
      cd "${OHOS_DIR}"
      "${HVIGORW_CMD}" assembleHap --mode module -p product=default -p buildMode=release --no-daemon
    )
    if [[ ! -f "${signed_hap}" ]]; then
      die "Signed release HAP not produced at '${signed_hap}'. Configure HarmonyOS release signingConfigs or use --resign-hap with hap-sign-tool."
    fi
    mkdir -p "$(dirname "${ARTIFACT_HAP}")"
    cp -f "${signed_hap}" "${ARTIFACT_HAP}"
    extract_hap_to_dir "${ARTIFACT_HAP}" "${STAGING_DIR}"
  fi
}

# ---------------------------------------------------------------------------
# Step 4: Stage-only archive assembly & BF-ARCH-14 dual-stage verification
# ---------------------------------------------------------------------------
package_stage_only_and_verify() {
  if [[ -n "${INPUT_HAP}" ]]; then
    extract_hap_to_dir "${INPUT_HAP}" "${STAGING_DIR}"
    generate_release_manifest "${STAGING_DIR}" "${STAGING_DIR}/resources/rawfile/release-manifest.json" 0
  else
    stage_repo_sources_if_missing "${STAGING_DIR}"
    if [[ -f "${STAGING_DIR}/libs/arm64-v8a/libh264_ohos_napi.so" && -f "${STAGING_DIR}/ets/modules.abc" && -f "${STAGING_DIR}/resources/rawfile/desktop_ui/index.html" ]]; then
      generate_release_manifest "${STAGING_DIR}" "${STAGING_DIR}/resources/rawfile/release-manifest.json" 0
    else
      generate_release_manifest "${STAGING_DIR}" "${STAGING_DIR}/resources/rawfile/release-manifest.json" 1
      log "INFO: Compiled libh264_ohos_napi.so / ets/modules.abc not supplied in --stage-only mode; static + source staging manifest complete."
      log "INFO: Pass --hap <path> or run full hvigorw assembleHap for strict BF-ARCH-14 binary check."
      return 0
    fi
  fi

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
  verify_bf_arch_14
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
    verify_bf_arch_14
  else
    log "--stage-only active: skipping hvigorw compilation (unsigned verification mode)."
    package_stage_only_and_verify
  fi
}

main
