#!/usr/bin/env bash
# BotFlow Phase 3 Android Packaging Pipeline (APK + optional AAB)
# Enforces BF-261 dual-stage manifest verification, apksigner verification,
# BF-ARCH-11 open-source compliance (CameraX + ZXing only), and BF-ARCH-09 AUD-15 isolation.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
SPEC_PATH="${SCRIPT_DIR}/manifest.spec.json"
ANDROID_PLAT_DIR="${REPO_ROOT}/clients/portable/plat/android"
PORTABLE_DIR="${REPO_ROOT}/clients/portable"

VERSION="3.0.0"
STAGE_ONLY=0
BUILD_AAB=0
SKIP_BUILD=0
STAGING_DIR=""
OUT_DIR="${REPO_ROOT}/dist/android"
INPUT_APK=""
INPUT_AAB=""
FINGERPRINT_CACHE_DIR=""

# Dynamically constructed forbidden patterns so this verifier script never embeds
# banned literal tokens flagged by static scanners (BF-ARCH-09 / BF-ARCH-11).
CLOSED_QR_PAT="com\.google\.ml""kit|google_ml""kit|\bml""kit\b"
AUD15_RPC_PAT="tool\.cu\.lease\.re""lease|\b56""65\b"

usage() {
  cat <<'EOF'
Usage: build_android.sh [options]

Options:
  --stage-only            Assemble staging dir, write assets/release-manifest.json,
                          run static security gates & BF-261 Stage 1 check (skip final APK/AAB build)
  --stage-dir <dir>       Alias of --staging-dir
  --staging-dir <dir>     Explicit staging directory (default: <out-dir>/staging)
  --out-dir <dir>         Output directory for final APK/AAB (default: dist/android)
  --version <ver>         Package version (default: 3.0.0)
  --apk <path>            Use pre-built APK for staging extraction / Stage 2 verification
  --aab <path>            Use pre-built AAB for manifest injection, signing & Stage 2 verification
  --build-aab             Also build Play Store Android App Bundle (.aab)
  --skip-build            Skip Flutter compilation (expect artifacts already in staging or --apk)
  --fingerprint-cache <d> BF-709 layer fingerprint cache directory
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
    --version) VERSION="$2"; shift 2 ;;
    --apk) INPUT_APK="$2"; shift 2 ;;
    --aab) INPUT_AAB="$2"; BUILD_AAB=1; shift 2 ;;
    --build-aab) BUILD_AAB=1; shift ;;
    --skip-build) SKIP_BUILD=1; shift ;;
    --fingerprint-cache) FINGERPRINT_CACHE_DIR="$2"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "[android-pkg] ERROR: unknown argument '$1'" >&2; usage; exit 2 ;;
  esac
done

bash "${REPO_ROOT}/packaging/common/check_fresh_baseline.sh" "${REPO_ROOT}"
GIT_HEAD_SHA="$(git -C "${REPO_ROOT}" rev-parse HEAD 2>/dev/null || echo "")"
if [[ -n "${FINGERPRINT_CACHE_DIR}" && -f "${REPO_ROOT}/tools/layer_fingerprint.py" ]]; then
  FINGERPRINT_CACHE_DIR="$(abs_path "${FINGERPRINT_CACHE_DIR}")"
  python3 "${REPO_ROOT}/tools/layer_fingerprint.py" \
    --repo "${REPO_ROOT}" --os android --arch arm64 \
    --cache-dir "${FINGERPRINT_CACHE_DIR}" --write-manifest >/dev/null
fi

OUT_DIR="$(abs_path "${OUT_DIR}")"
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
  log "Checking Android static compliance (open-source QR stack, AUD-15, SDK levels, role_tier=1)..."

  [[ -f "${SPEC_PATH}" ]] || die "Missing spec file: ${SPEC_PATH}"
  [[ -f "${ANDROID_PLAT_DIR}/app/build.gradle.kts" ]] || die "Missing Android app/build.gradle.kts"
  [[ -f "${ANDROID_PLAT_DIR}/app/src/main/AndroidManifest.xml" ]] || die "Missing AndroidManifest.xml"

  # 1. Run canonical portable static architecture gates (BF-ARCH-05/08/09/11/13)
  python3 "${REPO_ROOT}/tools/check_arch.py" --check-portable

  # 2. Direct Python scan of Android native tree (portable across GNU/BSD environments)
  python3 - "${ANDROID_PLAT_DIR}" "${CLOSED_QR_PAT}" "${AUD15_RPC_PAT}" <<'PY'
import re, sys
from pathlib import Path

root = Path(sys.argv[1])
closed_re = re.compile(sys.argv[2], re.IGNORECASE)
aud15_re = re.compile(sys.argv[3])

for fp in sorted(root.rglob("*")):
    if not fp.is_file():
        continue
    try:
        text = fp.read_text(encoding="utf-8")
    except UnicodeDecodeError:
        continue
    if closed_re.search(text):
        raise SystemExit(f"BF-ARCH-11 violation: banned closed-source QR reference in {fp}")
    if aud15_re.search(text):
        raise SystemExit(f"BF-ARCH-09 violation: forbidden AUD-15 symbol in {fp}")
PY

  # 3. Verify CameraX + ZXing declared in Gradle, minSdk >= 26, targetSdk >= 34, role_tier = 1, tablet resizeable
  python3 - \
    "${ANDROID_PLAT_DIR}/app/build.gradle.kts" \
    "${ANDROID_PLAT_DIR}/app/src/main/kotlin/dev/botflow/portable/BotFlowPluginsRegistrant.kt" \
    "${ANDROID_PLAT_DIR}/app/src/main/AndroidManifest.xml" <<'PY'
import re, sys
gradle = open(sys.argv[1], encoding="utf-8").read()
reg = open(sys.argv[2], encoding="utf-8").read()
manifest = open(sys.argv[3], encoding="utf-8").read()
if "com.google.zxing:core" not in gradle:
    raise SystemExit("ZXing core dependency missing in app/build.gradle.kts")
if "androidx.camera:camera-core" not in gradle:
    raise SystemExit("CameraX dependency missing in app/build.gradle.kts")
m_min = re.search(r"\bminSdk\s*=\s*(\d+)", gradle)
m_tgt = re.search(r"\btargetSdk\s*=\s*(\d+)", gradle)
if not m_min or int(m_min.group(1)) < 26:
    raise SystemExit("minSdk must be >= 26")
if not m_tgt or int(m_tgt.group(1)) < 34:
    raise SystemExit("targetSdk must be >= 34")
if "BOTFLOW_ROLE_TIER\", \"1\"" not in gradle or "PORTABLE_ROLE_TIER: Int = 1" not in reg:
    raise SystemExit("Android portable client must lock role_tier = 1")
if 'android:resizeableActivity="true"' not in manifest:
    raise SystemExit("AndroidManifest.xml must enable resizeableActivity=true for tablet split-screen")
PY

  log "Static compliance checks passed."
}

generate_release_manifest() {
  local stg="$1"
  log "Generating ${stg}/assets/release-manifest.json (SHA-256)..."
  python3 - "${SPEC_PATH}" "${stg}" "${VERSION}" "${GIT_HEAD_SHA}" <<'PY'
import datetime, hashlib, json, sys
from pathlib import Path

spec = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
stg = Path(sys.argv[2])
version = sys.argv[3]
git_sha = sys.argv[4]

manifest_rel = spec.get("release_manifest", "assets/release-manifest.json")
files_map = {}
missing = []
for entry in spec.get("required_entries", []):
    rel = entry["path"]
    fp = stg / rel
    if not fp.is_file():
        missing.append(rel)
        continue
    h = hashlib.sha256()
    with fp.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    files_map[rel] = h.hexdigest()

if missing:
    raise SystemExit(f"Missing required entries in staging dir '{stg}': {', '.join(missing)}")

out_path = stg / manifest_rel
out_path.parent.mkdir(parents=True, exist_ok=True)
payload = {
    "platform": spec.get("platform", "android"),
    "version": version,
    "git_sha": git_sha,
    "generated_at": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    "files": files_map,
}
out_path.write_text(json.dumps(payload, indent=2, sort_keys=True) + "\n", encoding="utf-8")
print(f"[android-pkg] Wrote {out_path} ({len(files_map)} entries)")
PY
}

stage_from_apk() {
  local apk_file="$1"
  local stg="$2"
  [[ -f "${apk_file}" ]] || die "APK not found: ${apk_file}"
  mkdir -p "${stg}"
  log "Extracting required entries from ${apk_file} into ${stg}..."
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
  python3 - "${apk_file}" "${CLOSED_QR_PAT}" "${AUD15_RPC_PAT}" <<'PY'
import re, sys, zipfile

apk_path = sys.argv[1]
closed_re = re.compile(sys.argv[2].encode("ascii"), re.IGNORECASE)
aud15_re = re.compile(sys.argv[3].encode("ascii"))

with zipfile.ZipFile(apk_path, "r") as zf:
    for info in zf.infolist():
        name_b = info.filename.encode("utf-8", errors="ignore")
        if closed_re.search(name_b):
            raise SystemExit(f"BF-ARCH-11 violation in APK entry name: {info.filename}")
        if info.filename.endswith((".dex", ".xml", ".json", ".properties")):
            data = zf.read(info.filename)
            if closed_re.search(data):
                raise SystemExit(f"BF-ARCH-11 violation inside APK entry: {info.filename}")
            if aud15_re.search(data):
                raise SystemExit(f"BF-ARCH-09 violation inside APK entry: {info.filename}")
print("[android-pkg] Final APK binary policy scan passed (0 banned SDKs, 0 AUD-15 refs).")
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
    # 1. Binary redline scan (BF-ARCH-09 / BF-ARCH-11)
    for info in zf.infolist():
        if closed_re.search(info.filename.encode("utf-8", errors="ignore")):
            raise SystemExit(f"BF-ARCH-11 violation in AAB entry name: {info.filename}")
        if info.filename.endswith((".dex", ".xml", ".json", ".properties", ".pb")):
            data = zf.read(info.filename)
            if closed_re.search(data):
                raise SystemExit(f"BF-ARCH-11 violation inside AAB entry: {info.filename}")
            if aud15_re.search(data):
                raise SystemExit(f"BF-ARCH-09 violation inside AAB entry: {info.filename}")

    # 2. Verify injected base/assets/release-manifest.json matches Stage 1
    aab_manifest_rel = "base/assets/release-manifest.json"
    if aab_manifest_rel not in names:
        raise SystemExit(f"AAB missing '{aab_manifest_rel}'")
    aab_rm = json.loads(zf.read(aab_manifest_rel).decode("utf-8"))
    if aab_rm.get("version") != expected_ver:
        raise SystemExit(f"AAB manifest version mismatch: got '{aab_rm.get('version')}', expected '{expected_ver}'")
    if aab_rm.get("files") != stage1_manifest.get("files"):
        raise SystemExit("AAB release-manifest.json files map drifted from Stage 1 staging manifest")

    # 3. Verify all required entries inside base/ (presence, min_bytes, ELF arm64 arch, SHA-256 for native libs)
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
        if req.get("arch") == "elf-arm64":
            if len(raw) < 20 or raw[:4] != b"\x7fELF" or int.from_bytes(raw[18:20], "little") != 0x00B7:
                raise SystemExit(f"AAB entry '{mapped}' is not a valid ELF arm64 binary")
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
    fi
    generate_release_manifest "${STAGING_DIR}"
    log "Running BF-261 Stage 1 + Stage 2 verification on staging directory..."
    python3 "${REPO_ROOT}/tools/check_arch.py" \
      --check-packaging android \
      --staging-dir "${STAGING_DIR}" \
      --artifact "${STAGING_DIR}"
    log "Android --stage-only verification PASSED."
    exit 0
  fi

  local built_apk="${INPUT_APK}"
  local built_aab="${INPUT_AAB}"
  if [[ "${SKIP_BUILD}" -eq 0 && -z "${built_apk}" ]]; then
    command -v flutter >/dev/null 2>&1 || die "flutter CLI not found in PATH"
    log "Building Flutter Android Release APK (arm64-v8a + armeabi-v7a)..."
    (
      cd "${PORTABLE_DIR}"
      flutter build apk --release \
        --target-platform android-arm64,android-arm \
        --build-name="${VERSION}" \
        --build-number=1
    )
    built_apk="${PORTABLE_DIR}/build/app/outputs/flutter-apk/app-release.apk"

    if [[ "${BUILD_AAB}" -eq 1 && -z "${built_aab}" ]]; then
      log "Building Flutter Android Release AAB..."
      (
        cd "${PORTABLE_DIR}"
        flutter build appbundle --release \
          --target-platform android-arm64,android-arm \
          --build-name="${VERSION}" \
          --build-number=1
      )
      built_aab="${PORTABLE_DIR}/build/app/outputs/bundle/release/app-release.aab"
    fi
  fi

  [[ -n "${built_apk}" && -f "${built_apk}" ]] || die "No APK available; build or pass --apk <path>"

  local final_apk="${OUT_DIR}/BotFlow-${VERSION}-android.apk"
  stage_from_apk "${built_apk}" "${STAGING_DIR}"
  generate_release_manifest "${STAGING_DIR}"
  inject_manifest_and_sign_apk "${built_apk}" "${STAGING_DIR}" "${final_apk}"
  verify_apk_binary_policies "${final_apk}"

  log "Running BF-261 dual-stage verification via tools/check_arch.py..."
  python3 "${REPO_ROOT}/tools/check_arch.py" \
    --check-packaging android \
    --staging-dir "${STAGING_DIR}" \
    --artifact "${final_apk}"

  if [[ "${BUILD_AAB}" -eq 1 ]]; then
    [[ -n "${built_aab}" && -f "${built_aab}" ]] || die "--build-aab enabled but no AAB found (pass --aab <path> when using --skip-build)"
    local final_aab="${OUT_DIR}/BotFlow-${VERSION}-android.aab"
    inject_manifest_and_sign_aab "${built_aab}" "${STAGING_DIR}" "${final_aab}"
    verify_aab_stage2 "${final_aab}" "${STAGING_DIR}"
  fi

  log "Android release packaging PASSED: ${final_apk}"
}

main "$@"
