#!/usr/bin/env bash
# BotFlow v3.0 Android Thin-Shell Packaging Pipeline (APK + optional AAB)
# Targets shipping `clients/mobile_shells/android` (Svelte 5 WebView + Kotlin native bridges)
# embedding compiled `packages/ui/dist` and canonical `clients/mobile_shells/bridge/bf_mobile_host_shim.js`.
# Enforces BF-261 dual-stage manifest verification (full recursive desktop_ui/** SHA-256),
# apksigner verification, BF-ARCH-11 open-source compliance, and BF-ARCH-09 AUD-15 isolation.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
SPEC_PATH="${SCRIPT_DIR}/manifest.spec.json"
ANDROID_SHELL_DIR="${REPO_ROOT}/clients/mobile_shells/android"
SYNC_UI_SCRIPT="${ANDROID_SHELL_DIR}/sync_desktop_ui.sh"
UI_DIST_DIR="${REPO_ROOT}/packages/ui/dist"
UI_DIST_EXPLICIT=0
SHIM_SRC="${REPO_ROOT}/clients/mobile_shells/bridge/bf_mobile_host_shim.js"
CHECK_ARCH="${REPO_ROOT}/tools/check_arch.py"

VERSION="3.1.0"
PACKAGE_LABEL=""
BRANCH_REF=""
BRANCH_TIER=""
APPLICATION_ID=""
APP_ID_SUFFIX=""
EFFECTIVE_APP_ID="io.botflow.mobile"
SIDELOAD_TAG=""
VERSION_LABEL_TOOL="${REPO_ROOT}/packaging/common/version_label.py"
STAGE_ONLY=0
BUILD_AAB=0
SKIP_BUILD=0
STAGING_DIR=""
OUT_DIR="${REPO_ROOT}/dist/android"
INPUT_APK=""
INPUT_AAB=""
FINGERPRINT_CACHE_DIR=""
FAST_PACK="${BOTFLOW_FAST_PACK:-0}"
CLEAN_BUILD=0
SECONDS=0
T_SYNC=0
T_GRADLE=0
T_VERIFY=0

# Dynamically constructed forbidden patterns so this verifier script never embeds
# banned literal tokens flagged by static scanners (BF-ARCH-09 / BF-ARCH-11).
CLOSED_QR_PAT="com\.google\.ml""kit|google_ml""kit|\bml""kit\b"
AUD15_RPC_PAT="tool\.cu\.lease\.re""lease|\b56""65\b"

usage() {
  cat <<'EOF'
Usage: build_android.sh [options]

Options:
  --stage-only            Validate clients/mobile_shells/android, assemble staging dir,
                          write assets/release-manifest.json (recursive desktop_ui/** SHA-256)
                          & run BF-261 Stage 1/2 check (skip Gradle compilation)
  --stage-dir <dir>       Alias of --staging-dir
  --staging-dir <dir>     Explicit staging directory (default: <out-dir>/staging)
  --out-dir <dir>         Output directory for final APK/AAB (default: dist/android)
  --ui-dist <dir>         Path to built shared UI dist (default: packages/ui/dist)
  --version <ver>         Package version (default: 3.1.0)
  --package-label <label> Optional DAO-148 tier package label (alias: --label)
  --branch-ref <ref>      Optional branch/ref hint for DAO-148 validation (alias: --branch)
  --application-id <id>   Optional sideload Android applicationId override (default: io.botflow.mobile)
  --app-id-suffix <suf>   Optional sideload applicationId suffix (e.g. .t2test -> io.botflow.mobile.t2test)
  --apk <path>            Use pre-built APK for staging extraction / Stage 2 verification
  --aab <path>            Use pre-built AAB for manifest injection, signing & Stage 2 verification
  --build-aab             Also build Play Store Android App Bundle (.aab) via Gradle bundleRelease
  --skip-build            Skip Gradle compilation (expect artifacts already in staging or --apk)
  --fingerprint-cache <d> BF-709 layer fingerprint cache directory
  --fast                  Fast local/hotfix pack (warm Gradle daemon + build-cache + parallel; or env BOTFLOW_FAST_PACK=1)
  --no-fast               Disable warm daemon even if BOTFLOW_FAST_PACK=1 (uses --no-daemon)
  --clean                 Run Gradle clean before assembling (default: keep incremental)
  -h, --help              Show this help
EOF
}

abs_path() {
  python3 -c 'import os,sys; print(os.path.abspath(sys.argv[1]))' "$1"
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --stage-only) STAGE_ONLY=1; shift ;;
    --stage-dir|--staging-dir) STAGING_DIR="$2"; shift 2 ;;
    --out-dir) OUT_DIR="$2"; shift 2 ;;
    --ui-dist|--desktop-dist) UI_DIST_DIR="$2"; UI_DIST_EXPLICIT=1; shift 2 ;;
    --version) VERSION="$2"; shift 2 ;;
    --package-label|--label) PACKAGE_LABEL="$2"; shift 2 ;;
    --branch-ref|--branch) BRANCH_REF="$2"; shift 2 ;;
    --application-id) APPLICATION_ID="$2"; shift 2 ;;
    --app-id-suffix) APP_ID_SUFFIX="$2"; shift 2 ;;
    --apk) INPUT_APK="$2"; shift 2 ;;
    --aab) INPUT_AAB="$2"; BUILD_AAB=1; shift 2 ;;
    --build-aab) BUILD_AAB=1; shift ;;
    --skip-build) SKIP_BUILD=1; shift ;;
    --fingerprint-cache) FINGERPRINT_CACHE_DIR="$2"; shift 2 ;;
    --fast) FAST_PACK=1; shift ;;
    --no-fast) FAST_PACK=0; shift ;;
    --clean) CLEAN_BUILD=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "[android-pkg] ERROR: unknown argument '$1'" >&2; usage; exit 2 ;;
  esac
done

validate_application_id_opts() {
  if [[ -n "${APPLICATION_ID}" && -n "${APP_ID_SUFFIX}" ]]; then
    echo "[android-pkg] ERROR: specify at most one of --application-id or --app-id-suffix (got both)" >&2
    exit 1
  fi
  if [[ -n "${APPLICATION_ID}" ]]; then
    if [[ ! "${APPLICATION_ID}" =~ ^[a-z][a-z0-9_]*(\.[a-z][a-z0-9_]*)+$ ]]; then
      echo "[android-pkg] ERROR: invalid --application-id '${APPLICATION_ID}' (must match ^[a-z][a-z0-9_]*(\.[a-z][a-z0-9_]*)+$)" >&2
      exit 1
    fi
    EFFECTIVE_APP_ID="${APPLICATION_ID}"
  elif [[ -n "${APP_ID_SUFFIX}" ]]; then
    if [[ ! "${APP_ID_SUFFIX}" =~ ^\.[a-z][a-z0-9_]*$ ]]; then
      echo "[android-pkg] ERROR: invalid --app-id-suffix '${APP_ID_SUFFIX}' (must match ^\.[a-z][a-z0-9_]*$)" >&2
      exit 1
    fi
    EFFECTIVE_APP_ID="io.botflow.mobile${APP_ID_SUFFIX}"
  else
    EFFECTIVE_APP_ID="io.botflow.mobile"
  fi

  if [[ "${EFFECTIVE_APP_ID}" != "io.botflow.mobile" ]]; then
    if [[ -n "${APP_ID_SUFFIX}" ]]; then
      SIDELOAD_TAG="${APP_ID_SUFFIX#.}"
    elif [[ "${EFFECTIVE_APP_ID}" == io.botflow.mobile.* ]]; then
      SIDELOAD_TAG="${EFFECTIVE_APP_ID#io.botflow.mobile.}"
      SIDELOAD_TAG="${SIDELOAD_TAG//./-}"
    else
      SIDELOAD_TAG="${EFFECTIVE_APP_ID//./-}"
    fi
  else
    SIDELOAD_TAG=""
  fi
}

validate_application_id_opts

if [[ -n "${PACKAGE_LABEL}" || -n "${BRANCH_REF}" ]]; then
  if [[ ! -f "${VERSION_LABEL_TOOL}" ]]; then
    echo "[android-pkg] ERROR: [DAO-148] missing version SSOT resolver: ${VERSION_LABEL_TOOL}" >&2
    exit 1
  fi
  vl_args=(--repo "${REPO_ROOT}" --check-no-semver-bump --format shell)
  [[ -n "${VERSION}" ]] && vl_args+=(--base-version-arg "${VERSION}")
  [[ -n "${PACKAGE_LABEL}" ]] && vl_args+=(--label "${PACKAGE_LABEL}")
  [[ -n "${BRANCH_REF}" ]] && vl_args+=(--ref "${BRANCH_REF}")
  VL_SHELL_OUT="$(python3 "${VERSION_LABEL_TOOL}" "${vl_args[@]}")"
  eval "${VL_SHELL_OUT}"
  VERSION="${BASE_VERSION}"
fi

bash "${REPO_ROOT}/packaging/common/check_fresh_baseline.sh" "${REPO_ROOT}"
GIT_HEAD_SHA="$(git -C "${REPO_ROOT}" rev-parse HEAD 2>/dev/null || echo "")"
if [[ -n "${FINGERPRINT_CACHE_DIR}" && -f "${REPO_ROOT}/tools/layer_fingerprint.py" ]]; then
  FINGERPRINT_CACHE_DIR="$(abs_path "${FINGERPRINT_CACHE_DIR}")"
  python3 "${REPO_ROOT}/tools/layer_fingerprint.py" \
    --repo "${REPO_ROOT}" --os android --arch arm64 \
    --cache-dir "${FINGERPRINT_CACHE_DIR}" --write-manifest >/dev/null
fi

OUT_DIR="$(abs_path "${OUT_DIR}")"
UI_DIST_DIR="$(abs_path "${UI_DIST_DIR}")"
if [[ -z "${STAGING_DIR}" ]]; then
  STAGING_DIR="${OUT_DIR}/staging"
else
  STAGING_DIR="$(abs_path "${STAGING_DIR}")"
fi
if [[ -n "${INPUT_APK}" ]]; then
  INPUT_APK="$(abs_path "${INPUT_APK}")"
fi
if [[ -n "${INPUT_AAB}" ]]; then
  INPUT_AAB="$(abs_path "${INPUT_AAB}")"
fi

log() {
  echo "[android-pkg] $*"
}

die() {
  echo "[android-pkg] ERROR: $*" >&2
  exit 1
}

check_static_compliance() {
  log "Checking Android thin-shell static compliance (clients/mobile_shells/android, AUD-15, SDK levels, role_tier=1)..."

  [[ -f "${SPEC_PATH}" ]] || die "Missing spec file: ${SPEC_PATH}"
  [[ -d "${ANDROID_SHELL_DIR}" ]] || die "Missing Android shell directory: ${ANDROID_SHELL_DIR}"
  [[ -f "${ANDROID_SHELL_DIR}/app/build.gradle.kts" ]] || die "Missing Android app/build.gradle.kts"
  [[ -f "${ANDROID_SHELL_DIR}/app/src/main/AndroidManifest.xml" ]] || die "Missing AndroidManifest.xml"
  [[ -x "${ANDROID_SHELL_DIR}/gradlew" ]] || die "Missing executable gradlew in ${ANDROID_SHELL_DIR}"
  [[ -f "${SYNC_UI_SCRIPT}" ]] || die "Missing sync_desktop_ui.sh: ${SYNC_UI_SCRIPT}"
  [[ -f "${SHIM_SRC}" ]] || die "Missing canonical mobile host shim: ${SHIM_SRC}"

  python3 "${CHECK_ARCH}" --root "${REPO_ROOT}" --check-portable

  python3 - "${ANDROID_SHELL_DIR}" "${CLOSED_QR_PAT}" "${AUD15_RPC_PAT}" <<'PY'
import re, sys
from pathlib import Path

root = Path(sys.argv[1])
closed_re = re.compile(sys.argv[2], re.IGNORECASE)
aud15_re = re.compile(sys.argv[3])
aud15_guard_allow = {"BotFlowBridgeContract.kt", "AndroidNetworkBridge.kt"}
skip_dirs = {"build", ".gradle", "assets"}

for fp in sorted(root.rglob("*")):
    if not fp.is_file():
        continue
    rel_parts = set(fp.relative_to(root).parts)
    if rel_parts & skip_dirs:
        continue
    try:
        text = fp.read_text(encoding="utf-8")
    except UnicodeDecodeError:
        continue
    if closed_re.search(text):
        raise SystemExit(f"BF-ARCH-11 violation: banned closed-source QR reference in {fp}")
    if "test" in rel_parts or fp.name in aud15_guard_allow:
        continue
    if aud15_re.search(text):
        raise SystemExit(f"BF-ARCH-09 violation: forbidden AUD-15 symbol in {fp}")
PY

  python3 - \
    "${ANDROID_SHELL_DIR}/app/build.gradle.kts" \
    "${ANDROID_SHELL_DIR}/app/src/main/AndroidManifest.xml" \
    "${ANDROID_SHELL_DIR}/app/src/main/kotlin/io/botflow/mobile/shell/MainActivity.kt" \
    "${ANDROID_SHELL_DIR}/app/src/main/kotlin/io/botflow/mobile/shell/BotFlowBridgeContract.kt" \
    "${ANDROID_SHELL_DIR}/app/src/main/kotlin/io/botflow/mobile/shell/bridges/AndroidNetworkBridge.kt" \
    "${SYNC_UI_SCRIPT}" \
    "${SHIM_SRC}" <<'PY'
import re, sys
from pathlib import Path

gradle = Path(sys.argv[1]).read_text(encoding="utf-8")
manifest = Path(sys.argv[2]).read_text(encoding="utf-8")
main_act = Path(sys.argv[3]).read_text(encoding="utf-8")
contract = Path(sys.argv[4]).read_text(encoding="utf-8")
net_bridge = Path(sys.argv[5]).read_text(encoding="utf-8")
sync_sh = Path(sys.argv[6]).read_text(encoding="utf-8")
shim = Path(sys.argv[7]).read_text(encoding="utf-8")

m_min = re.search(r"\bminSdk\s*=\s*(\d+)", gradle)
m_tgt = re.search(r"\btargetSdk\s*=\s*(\d+)", gradle)
if not m_min or int(m_min.group(1)) < 26:
    raise SystemExit("minSdk must be >= 26 in clients/mobile_shells/android/app/build.gradle.kts")
if not m_tgt or int(m_tgt.group(1)) < 34:
    raise SystemExit("targetSdk must be >= 34 in clients/mobile_shells/android/app/build.gradle.kts")
if 'BOTFLOW_ROLE_TIER", "1"' not in gradle:
    raise SystemExit("Android mobile shell must lock BOTFLOW_ROLE_TIER = 1")
if "androidx.webkit:webkit" not in gradle:
    raise SystemExit("androidx.webkit:webkit dependency missing in app/build.gradle.kts")
if 'android:allowBackup="false"' not in manifest:
    raise SystemExit("AndroidManifest.xml must enforce android:allowBackup=\"false\"")
if ".MainActivity" not in manifest or "class MainActivity" not in main_act:
    raise SystemExit("Android thin-shell MainActivity entry missing")
if "isForbiddenControlOnlyRpc" not in contract or "isForbiddenControlOnlyRpc" not in net_bridge:
    raise SystemExit("AUD-15 control-only guard missing in BotFlowBridgeContract/AndroidNetworkBridge")
if "packages/ui/dist" not in sync_sh:
    raise SystemExit("clients/mobile_shells/android/sync_desktop_ui.sh must default to packages/ui/dist")
if "control_only_rpc_forbidden" not in shim:
    raise SystemExit("AUD-15 control-only guard missing in bf_mobile_host_shim.js")
PY

  log "Static compliance checks passed."
}

generate_release_manifest() {
  local stg="$1"
  local allow_partial="${2:-0}"
  log "Generating ${stg}/assets/release-manifest.json (full recursive desktop_ui/** SHA-256)..."
  python3 - "${SPEC_PATH}" "${stg}" "${VERSION}" "${GIT_HEAD_SHA}" "${allow_partial}" "${SHIM_SRC}" "${UI_DIST_DIR}" "${EFFECTIVE_APP_ID}" "${PACKAGE_LABEL}" "${BRANCH_TIER}" "${BRANCH_REF}" <<'PY'
import datetime, hashlib, json, sys
from pathlib import Path

spec = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
stg = Path(sys.argv[2]).resolve()
version = sys.argv[3]
git_sha = sys.argv[4]
allow_partial = sys.argv[5] == "1"
shim_src = Path(sys.argv[6]).resolve()
ui_dist_dir = Path(sys.argv[7]).resolve()
effective_app_id = sys.argv[8] if len(sys.argv) > 8 and sys.argv[8] else "io.botflow.mobile"
package_label = sys.argv[9] if len(sys.argv) > 9 else ""
branch_tier = sys.argv[10] if len(sys.argv) > 10 else ""
branch_ref = sys.argv[11] if len(sys.argv) > 11 else ""

def sha256_file(fp: Path) -> str:
    h = hashlib.sha256()
    with fp.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()

manifest_rel = spec.get("release_manifest", "assets/release-manifest.json")
files_map = {}
missing = []

for entry in spec.get("required_entries", []):
    rel = entry["path"]
    fp = stg / rel
    if not fp.is_file():
        missing.append(rel)
        continue
    files_map[rel] = sha256_file(fp)

# Full recursive desktop_ui/** SHA-256 coverage (FE_LLD_BE_BOUNDARY §3.2)
desktop_ui_root = stg / "assets/desktop_ui"
desktop_ui_count = 0
if desktop_ui_root.is_dir():
    for fp in sorted(desktop_ui_root.rglob("*")):
        if not fp.is_file():
            continue
        rel = fp.relative_to(stg).as_posix()
        files_map[rel] = sha256_file(fp)
        desktop_ui_count += 1

shim_rel = "assets/desktop_ui/bf_mobile_host_shim.js"
if shim_rel not in files_map:
    raise SystemExit(f"Missing canonical shim in Android staging: {shim_rel}")
expected_shim_sha = sha256_file(shim_src)
if files_map[shim_rel] != expected_shim_sha:
    raise SystemExit(f"bf_mobile_host_shim.js SHA mismatch: staged={files_map[shim_rel]} canonical={expected_shim_sha}")

if (ui_dist_dir / "index.html").is_file() and desktop_ui_root.is_dir():
    for src_f in sorted(ui_dist_dir.rglob("*")):
        if not src_f.is_file():
            continue
        rel_ui = src_f.relative_to(ui_dist_dir).as_posix()
        key = f"assets/desktop_ui/{rel_ui}"
        if key not in files_map:
            raise SystemExit(f"Missing synced desktop_ui file in Android staging: {key}")
        if files_map[key] != sha256_file(src_f):
            raise SystemExit(f"desktop_ui SHA mismatch in Android staging for {key}")

if missing and not allow_partial:
    raise SystemExit(f"Missing required entries in staging dir '{stg}': {', '.join(missing)}")

out_path = stg / manifest_rel
out_path.parent.mkdir(parents=True, exist_ok=True)
payload = {
    "platform": spec.get("platform", "android"),
    "version": version,
    "application_id": effective_app_id,
    "git_sha": git_sha,
    "generated_at": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    "shim_sha256": expected_shim_sha,
    "desktop_ui_file_count": desktop_ui_count,
    "files": dict(sorted(files_map.items())),
}
if package_label:
    payload["package_label"] = package_label
if branch_tier:
    payload["branch_tier"] = branch_tier
if branch_ref:
    payload["branch_ref"] = branch_ref
out_path.write_text(json.dumps(payload, indent=2, sort_keys=True) + "\n", encoding="utf-8")
print(f"[android-pkg] Wrote {out_path} ({len(files_map)} entries, {desktop_ui_count} desktop_ui/** files, shim={expected_shim_sha[:12]}, missing={len(missing)})")
PY
}

stage_repo_sources_if_missing() {
  local stg="$1"
  mkdir -p "${stg}/assets/desktop_ui"
  if [[ ! -f "${stg}/AndroidManifest.xml" ]]; then
    cp "${ANDROID_SHELL_DIR}/app/src/main/AndroidManifest.xml" "${stg}/AndroidManifest.xml"
  fi
  if [[ "${UI_DIST_EXPLICIT}" -eq 1 && ! -f "${UI_DIST_DIR}/index.html" ]]; then
    die "explicit --ui-dist missing index.html: ${UI_DIST_DIR}"
  fi
  if [[ -f "${UI_DIST_DIR}/index.html" ]]; then
    cp -R "${UI_DIST_DIR}/." "${stg}/assets/desktop_ui/"
  elif [[ -f "${ANDROID_SHELL_DIR}/app/src/main/assets/desktop_ui/index.html" ]]; then
    cp -R "${ANDROID_SHELL_DIR}/app/src/main/assets/desktop_ui/." "${stg}/assets/desktop_ui/"
  elif [[ -f "${REPO_ROOT}/packages/ui/index.html" ]]; then
    cp "${REPO_ROOT}/packages/ui/index.html" "${stg}/assets/desktop_ui/index.html"
  fi
  cp "${SHIM_SRC}" "${stg}/assets/desktop_ui/bf_mobile_host_shim.js"
}

stage_from_apk() {
  local apk_file="$1"
  local stg="$2"
  [[ -f "${apk_file}" ]] || die "APK not found: ${apk_file}"
  mkdir -p "${stg}"
  log "Extracting required entries & full assets/desktop_ui/** from ${apk_file} into ${stg}..."
  python3 - "${SPEC_PATH}" "${apk_file}" "${stg}" <<'PY'
import json, sys, zipfile
from pathlib import Path

spec = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
apk_path = Path(sys.argv[2])
stg = Path(sys.argv[3])

with zipfile.ZipFile(apk_path, "r") as zf:
    names = set(zf.namelist())
    for entry in spec.get("required_entries", []):
        rel = entry["path"]
        if rel not in names:
            raise SystemExit(f"APK '{apk_path}' missing required entry '{rel}'")
        dst = stg / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(zf.read(rel))
    for info in zf.infolist():
        if info.is_dir():
            continue
        if info.filename.startswith("assets/desktop_ui/"):
            dst = stg / info.filename
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(zf.read(info.filename))
PY
}

inject_manifest_and_sign_apk() {
  local src_apk="$1"
  local stg="$2"
  local out_apk="$3"

  local unsigned_apk="${OUT_DIR}/BotFlow-${VERSION}-android-unsigned.apk"
  local aligned_apk="${OUT_DIR}/BotFlow-${VERSION}-android-aligned.apk"
  cp "${src_apk}" "${unsigned_apk}"

  log "Injecting assets/release-manifest.json into APK..."
  python3 - "${unsigned_apk}" "${stg}/assets/release-manifest.json" <<'PY'
import sys, zipfile
from pathlib import Path

apk_path = Path(sys.argv[1])
manifest_path = Path(sys.argv[2])
manifest_bytes = manifest_path.read_bytes()
tmp_path = apk_path.with_suffix(".tmp.apk")

with zipfile.ZipFile(apk_path, "r") as zin, zipfile.ZipFile(tmp_path, "w") as zout:
    for item in zin.infolist():
        if item.filename == "assets/release-manifest.json" or item.filename.startswith("META-INF/"):
            continue
        zout.writestr(item, zin.read(item.filename))
    zout.writestr("assets/release-manifest.json", manifest_bytes, compress_type=zipfile.ZIP_DEFLATED)

tmp_path.replace(apk_path)
PY

  if command -v zipalign >/dev/null 2>&1; then
    zipalign -f -p 4 "${unsigned_apk}" "${aligned_apk}"
  else
    cp "${unsigned_apk}" "${aligned_apk}"
  fi

  if command -v apksigner >/dev/null 2>&1 && [[ -n "${BOTFLOW_ANDROID_KEYSTORE:-}" ]]; then
    log "Signing APK with apksigner..."
    apksigner sign \
      --ks "${BOTFLOW_ANDROID_KEYSTORE}" \
      --ks-key-alias "${BOTFLOW_ANDROID_KEY_ALIAS:-botflow}" \
      --ks-pass "env:BOTFLOW_ANDROID_STORE_PASSWORD" \
      --key-pass "env:BOTFLOW_ANDROID_KEY_PASSWORD" \
      --out "${out_apk}" \
      "${aligned_apk}"
    log "Verifying APK signature with apksigner..."
    apksigner verify --verbose "${out_apk}"
  else
    cp "${aligned_apk}" "${out_apk}"
    if command -v apksigner >/dev/null 2>&1; then
      log "Running apksigner verify (if already signed)..."
      apksigner verify "${out_apk}" || log "WARN: APK unsigned (set BOTFLOW_ANDROID_KEYSTORE for release signing)"
    else
      log "WARN: apksigner not found in PATH; skipping signature verification in local environment"
    fi
  fi

  rm -f "${unsigned_apk}" "${aligned_apk}"
}

verify_apk_binary_policies() {
  local apk_file="$1"
  log "Scanning final APK binary contents for BF-ARCH-09 / BF-ARCH-11 redlines..."
  python3 - "${apk_file}" "${CLOSED_QR_PAT}" "${AUD15_RPC_PAT}" "${SHIM_SRC}" <<'PY'
import hashlib, re, sys, zipfile
from pathlib import Path

apk_path = sys.argv[1]
closed_re = re.compile(sys.argv[2].encode("ascii"), re.IGNORECASE)
aud15_re = re.compile(sys.argv[3].encode("ascii"))
canonical_shim_sha = hashlib.sha256(Path(sys.argv[4]).read_bytes()).hexdigest()

with zipfile.ZipFile(apk_path, "r") as zf:
    names = set(zf.namelist())
    if "assets/desktop_ui/bf_mobile_host_shim.js" not in names:
        raise SystemExit("APK missing assets/desktop_ui/bf_mobile_host_shim.js")
    shim_bytes = zf.read("assets/desktop_ui/bf_mobile_host_shim.js")
    if b"control_only_rpc_forbidden" not in shim_bytes:
        raise SystemExit("AUD-15 shim guard missing inside APK bf_mobile_host_shim.js")
    if hashlib.sha256(shim_bytes).hexdigest() != canonical_shim_sha:
        raise SystemExit("APK bf_mobile_host_shim.js drifted from canonical clients/mobile_shells/bridge/bf_mobile_host_shim.js")
    for info in zf.infolist():
        name_b = info.filename.encode("utf-8", errors="ignore")
        if closed_re.search(name_b):
            raise SystemExit(f"BF-ARCH-11 violation in APK entry name: {info.filename}")
        if info.filename.endswith((".dex", ".xml", ".json", ".properties")):
            data = zf.read(info.filename)
            if closed_re.search(data):
                raise SystemExit(f"BF-ARCH-11 violation inside APK entry: {info.filename}")
            if not info.filename.endswith(".dex") and aud15_re.search(data):
                raise SystemExit(f"BF-ARCH-09 violation inside APK metadata entry: {info.filename}")
print("[android-pkg] Final APK binary policy scan passed (0 banned SDKs, canonical shim & AUD-15 guard verified).")
PY
}

inject_manifest_and_sign_aab() {
  local src_aab="$1"
  local stg="$2"
  local out_aab="$3"

  [[ -f "${src_aab}" ]] || die "AAB not found: ${src_aab}"
  local work_aab="${OUT_DIR}/BotFlow-${VERSION}-android-unsigned.aab"
  cp "${src_aab}" "${work_aab}"

  log "Injecting base/assets/release-manifest.json into AAB..."
  python3 - "${work_aab}" "${stg}/assets/release-manifest.json" <<'PY'
import sys, zipfile
from pathlib import Path

aab_path = Path(sys.argv[1])
manifest_path = Path(sys.argv[2])
manifest_bytes = manifest_path.read_bytes()
tmp_path = aab_path.with_suffix(".tmp.aab")

with zipfile.ZipFile(aab_path, "r") as zin, zipfile.ZipFile(tmp_path, "w") as zout:
    for item in zin.infolist():
        if item.filename == "base/assets/release-manifest.json" or item.filename.startswith("META-INF/"):
            continue
        zout.writestr(item, zin.read(item.filename))
    zout.writestr("base/assets/release-manifest.json", manifest_bytes, compress_type=zipfile.ZIP_DEFLATED)

tmp_path.replace(aab_path)
PY

  if command -v jarsigner >/dev/null 2>&1 && [[ -n "${BOTFLOW_ANDROID_KEYSTORE:-}" ]]; then
    log "Signing AAB with jarsigner..."
    jarsigner -sigalg SHA256withRSA -digestalg SHA-256 \
      -keystore "${BOTFLOW_ANDROID_KEYSTORE}" \
      -storepass:env BOTFLOW_ANDROID_STORE_PASSWORD \
      -keypass:env BOTFLOW_ANDROID_KEY_PASSWORD \
      -signedjar "${out_aab}" \
      "${work_aab}" \
      "${BOTFLOW_ANDROID_KEY_ALIAS:-botflow}"
    log "Verifying AAB signature with jarsigner..."
    jarsigner -verify -strict "${out_aab}"
  else
    cp "${work_aab}" "${out_aab}"
    if command -v jarsigner >/dev/null 2>&1; then
      jarsigner -verify "${out_aab}" >/dev/null 2>&1 \
        || log "WARN: AAB unsigned (set BOTFLOW_ANDROID_KEYSTORE for release signing)"
    else
      log "WARN: jarsigner not found in PATH; skipping AAB signature verification in local environment"
    fi
  fi

  rm -f "${work_aab}"
}

verify_aab_stage2() {
  local aab_file="$1"
  local stg="$2"
  log "Running BF-261 Stage 2 & policy verification on AAB: ${aab_file}..."
  python3 - "${SPEC_PATH}" "${stg}" "${aab_file}" "${VERSION}" "${CLOSED_QR_PAT}" "${AUD15_RPC_PAT}" <<'PY'
import hashlib, json, re, sys, zipfile
from pathlib import Path

spec = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
stg = Path(sys.argv[2])
aab_path = Path(sys.argv[3])
expected_ver = sys.argv[4]
closed_re = re.compile(sys.argv[5].encode("ascii"), re.IGNORECASE)
aud15_re = re.compile(sys.argv[6].encode("ascii"))

stage1_manifest = json.loads((stg / spec.get("release_manifest", "assets/release-manifest.json")).read_text(encoding="utf-8"))

def aab_entry_path(apk_rel: str) -> str:
    if apk_rel == "AndroidManifest.xml":
        return "base/manifest/AndroidManifest.xml"
    if apk_rel == "classes.dex":
        return "base/dex/classes.dex"
    return f"base/{apk_rel}"

with zipfile.ZipFile(aab_path, "r") as zf:
    names = set(zf.namelist())
    for info in zf.infolist():
        if closed_re.search(info.filename.encode("utf-8", errors="ignore")):
            raise SystemExit(f"BF-ARCH-11 violation in AAB entry name: {info.filename}")
        if info.filename.endswith((".dex", ".xml", ".json", ".properties", ".pb")):
            data = zf.read(info.filename)
            if closed_re.search(data):
                raise SystemExit(f"BF-ARCH-11 violation inside AAB entry: {info.filename}")
            if not info.filename.endswith(".dex") and aud15_re.search(data):
                raise SystemExit(f"BF-ARCH-09 violation inside AAB metadata entry: {info.filename}")

    aab_manifest_rel = "base/assets/release-manifest.json"
    if aab_manifest_rel not in names:
        raise SystemExit(f"AAB missing '{aab_manifest_rel}'")
    aab_rm = json.loads(zf.read(aab_manifest_rel).decode("utf-8"))
    if aab_rm.get("version") != expected_ver:
        raise SystemExit(f"AAB manifest version mismatch: got '{aab_rm.get('version')}', expected '{expected_ver}'")
    if aab_rm.get("files") != stage1_manifest.get("files"):
        raise SystemExit("AAB release-manifest.json files map drifted from Stage 1 staging manifest")

    rm_files = aab_rm.get("files", {})
    for req in spec.get("required_entries", []):
        apk_rel = req["path"]
        mapped = aab_entry_path(apk_rel)
        if mapped not in names:
            raise SystemExit(f"AAB missing required entry '{mapped}' (mapped from '{apk_rel}')")
        raw = zf.read(mapped)
        min_bytes = int(req.get("min_bytes", 1))
        if len(raw) < min_bytes:
            raise SystemExit(f"AAB entry '{mapped}' too small: {len(raw)} < {min_bytes}")
        if apk_rel.startswith("assets/"):
            actual_sha = hashlib.sha256(raw).hexdigest()
            if rm_files.get(apk_rel) != actual_sha:
                raise SystemExit(f"AAB Stage 2 SHA-256 mismatch for '{mapped}': manifest={rm_files.get(apk_rel)} actual={actual_sha}")

print(f"[android-pkg] Final AAB Stage 2 & policy verification PASSED: {aab_path}")
PY
}

main() {
  mkdir -p "${OUT_DIR}" "${STAGING_DIR}"
  check_static_compliance

  if [[ "${STAGE_ONLY}" -eq 1 ]]; then
    if [[ -n "${INPUT_APK}" ]]; then
      stage_from_apk "${INPUT_APK}" "${STAGING_DIR}"
      generate_release_manifest "${STAGING_DIR}" 0
      log "Running strict BF-261 Stage 1 + Stage 2 verification on staging directory..."
      python3 "${CHECK_ARCH}" \
        --root "${REPO_ROOT}" \
        --check-packaging android \
        --staging-dir "${STAGING_DIR}" \
        --artifact "${STAGING_DIR}"
      log "Android --stage-only (strict --apk) verification PASSED."
      exit 0
    fi

    stage_repo_sources_if_missing "${STAGING_DIR}"
    if [[ -f "${STAGING_DIR}/classes.dex" && -f "${STAGING_DIR}/assets/desktop_ui/index.html" ]]; then
      generate_release_manifest "${STAGING_DIR}" 0
      log "Running strict BF-261 Stage 1 + Stage 2 verification on staging directory..."
      python3 "${CHECK_ARCH}" \
        --root "${REPO_ROOT}" \
        --check-packaging android \
        --staging-dir "${STAGING_DIR}" \
        --artifact "${STAGING_DIR}"
    else
      generate_release_manifest "${STAGING_DIR}" 1
      log "INFO: Compiled classes.dex not supplied in --stage-only mode; static + source staging manifest complete."
      log "INFO: Pass --apk <path> or run full Gradle assembleRelease for strict BF-261 binary check."
    fi
    log "Android --stage-only verification PASSED."
    exit 0
  fi

  local built_apk="${INPUT_APK}"
  local built_aab="${INPUT_AAB}"
  if [[ "${SKIP_BUILD}" -eq 0 && -z "${built_apk}" ]]; then
    [[ -f "${UI_DIST_DIR}/index.html" ]] || die "shared UI dist not found at ${UI_DIST_DIR}/index.html; run 'pnpm --dir packages/ui run build' or pass --ui-dist"
    local t_sync_start=${SECONDS}
    log "Syncing desktop_ui + bf_mobile_host_shim.js into clients/mobile_shells/android..."
    bash "${SYNC_UI_SCRIPT}" "${UI_DIST_DIR}"
    T_SYNC=$((SECONDS - t_sync_start))

    local t_gradle_start=${SECONDS}
    local gradle_flags=(--build-cache --parallel)
    if [[ "${FAST_PACK}" -eq 0 ]]; then
      gradle_flags+=(--no-daemon)
    fi
    local gradle_prop_args=()
    if [[ -n "${APPLICATION_ID}" ]]; then
      gradle_prop_args+=("-PbotflowApplicationId=${APPLICATION_ID}")
    elif [[ -n "${APP_ID_SUFFIX}" ]]; then
      gradle_prop_args+=("-PbotflowAppIdSuffix=${APP_ID_SUFFIX}")
    fi
    local gradle_tasks=(assembleRelease)
    if [[ "${CLEAN_BUILD}" -eq 1 ]]; then
      gradle_tasks=(clean assembleRelease)
    fi
    log "Building Android thin-shell Release APK via Gradle (applicationId=${EFFECTIVE_APP_ID} ${gradle_flags[*]} ${gradle_prop_args[*]:-} ${gradle_tasks[*]})..."
    (
      cd "${ANDROID_SHELL_DIR}"
      ./gradlew "${gradle_flags[@]}" ${gradle_prop_args[@]+"${gradle_prop_args[@]}"} "${gradle_tasks[@]}"
    )
    built_apk="${ANDROID_SHELL_DIR}/app/build/outputs/apk/release/app-release.apk"

    if [[ "${BUILD_AAB}" -eq 1 && -z "${built_aab}" ]]; then
      log "Building Android thin-shell Release AAB via Gradle (applicationId=${EFFECTIVE_APP_ID} ${gradle_flags[*]} ${gradle_prop_args[*]:-} bundleRelease)..."
      (
        cd "${ANDROID_SHELL_DIR}"
        ./gradlew "${gradle_flags[@]}" ${gradle_prop_args[@]+"${gradle_prop_args[@]}"} bundleRelease
      )
      built_aab="${ANDROID_SHELL_DIR}/app/build/outputs/bundle/release/app-release.aab"
    fi
    T_GRADLE=$((SECONDS - t_gradle_start))
  fi

  [[ -n "${built_apk}" && -f "${built_apk}" ]] || die "No APK available; build via Gradle or pass --apk <path>"

  local t_verify_start=${SECONDS}
  local artifact_ver="${PACKAGE_LABEL:-${VERSION}}"
  local apk_suffix=""
  if [[ -n "${SIDELOAD_TAG}" ]]; then
    apk_suffix="-${SIDELOAD_TAG}"
  fi
  local final_apk="${OUT_DIR}/BotFlow-${artifact_ver}-android${apk_suffix}.apk"
  stage_from_apk "${built_apk}" "${STAGING_DIR}"
  generate_release_manifest "${STAGING_DIR}" 0
  inject_manifest_and_sign_apk "${built_apk}" "${STAGING_DIR}" "${final_apk}"
  verify_apk_binary_policies "${final_apk}"

  log "Running BF-261 dual-stage verification via tools/check_arch.py..."
  python3 "${CHECK_ARCH}" \
    --root "${REPO_ROOT}" \
    --check-packaging android \
    --staging-dir "${STAGING_DIR}" \
    --artifact "${final_apk}"

  if [[ "${BUILD_AAB}" -eq 1 ]]; then
    [[ -n "${built_aab}" && -f "${built_aab}" ]] || die "--build-aab enabled but no AAB found (pass --aab <path> when using --skip-build)"
    local final_aab="${OUT_DIR}/BotFlow-${artifact_ver}-android${apk_suffix}.aab"
    inject_manifest_and_sign_aab "${built_aab}" "${STAGING_DIR}" "${final_aab}"
    verify_aab_stage2 "${final_aab}" "${STAGING_DIR}"
  fi
  T_VERIFY=$((SECONDS - t_verify_start))

  echo "[android-pkg][TIMING] fast=${FAST_PACK} clean=${CLEAN_BUILD} total=${SECONDS}s sync_ui=${T_SYNC}s gradle=${T_GRADLE}s verify=${T_VERIFY}s"
  log "Android release packaging PASSED: ${final_apk}"
}

main "$@"
