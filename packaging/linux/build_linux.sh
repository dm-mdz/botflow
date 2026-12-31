#!/usr/bin/env bash
# BotFlow Phase 3 Linux Packaging Pipeline (x86_64 AppDir/AppImage + Headless Server tar.gz)
# Enforces ldd glibc whitelist checks, embedded Electron runtime + icons, unprivileged userns
# detection in AppRun, app.asar self-check, headless smoke checks, and BF-261 dual-stage manifest verification.

set -euo pipefail
export COPYFILE_DISABLE=1

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
SPEC_PATH="${SCRIPT_DIR}/manifest.spec.json"
HEADLESS_SPEC_PATH="${SCRIPT_DIR}/manifest.headless.spec.json"
SERVICE_TEMPLATE="${SCRIPT_DIR}/botflow-core.service"
CACERT_SRC="${REPO_ROOT}/packaging/common/cacert.pem"
ICON_SRC="${REPO_ROOT}/packages/ui/src/assets/app-icon.png"

VERSION=""
PACKAGE_LABEL=""
BRANCH_REF=""
BRANCH_TIER=""
BUILD_MODE=""
RC_NUM="${BOTFLOW_RC_NUM:-1}"
SHORT_SHA=0
VERSION_LABEL_TOOL="${REPO_ROOT}/packaging/common/version_label.py"
STAGE_ONLY=0
HEADLESS_ONLY=0
APPIMAGE_ONLY=0
SKIP_BUILD=0
STAGING_DIR=""
OUT_DIR="${REPO_ROOT}/dist/linux"
BUILD_DIR="${REPO_ROOT}/build-linux-release"
CORE_BUILD_DIR_EXPLICIT=0
UI_DIST_DIR=""
SHELL_DIST_DIR=""
APP_ASAR_SRC=""
AFAR_HOST_SRC="${BOTFLOW_AFAR_HOST_BIN:-}"
AFAR_VIEWER_SRC="${BOTFLOW_AFAR_VIEWER_BIN:-}"
ALLOW_MISSING_AFAR_VIEWER=0
ELECTRON_DIST_DIR="${BOTFLOW_ELECTRON_DIST_DIR:-}"
FINGERPRINT_CACHE_DIR=""
FP_TOOL="${REPO_ROOT}/tools/layer_fingerprint.py"
CORE_CACHE_DIR=""
UI_CACHE_DIR=""
CORE_CACHE_HIT=0
INSTALL_DIR=""
FAST_PACK="${BOTFLOW_FAST_PACK:-0}"
CLEAN_BUILD=0
SECONDS=0
T_CORE=0
T_UI=0
T_PACK=0
T_VERIFY=0

usage() {
  cat <<'EOF'
Usage: build_linux.sh [options]

Options:
  --stage-only            Assemble AppDir staging + release-manifest.json and run BF-261 check
  --headless-only         Build & verify only botflow-core-<ver>-linux-x64.tar.gz
  --appimage-only         Build & verify only BotFlow-<ver>-x86_64.AppImage / appdir tar.gz
  --skip-build            Skip CMake/Electron compilation (use pre-populated staging binaries)
  --stage-dir <dir>       Alias of --staging-dir
  --staging-dir <dir>     Explicit AppDir staging directory (default: <out-dir>/BotFlow.AppDir)
  --out-dir <dir>         Output directory for final deliverables (default: dist/linux)
  --build-dir <dir>       CMake build directory (default: build-linux-release)
  --core-build-dir <dir>  Alias of --build-dir (uses prebuilt binaries if present)
  --ui-dist-dir <dir>     Prebuilt Desktop UI dist directory (skip npm/pnpm UI build)
  --shell-dist-dir <dir>  Prebuilt Desktop Shell dist directory (skip npm/pnpm Shell build)
  --app-asar <path>       Prebuilt resources/app.asar file
  --afar-host <path>      Prebuilt linux-x64 afar-host v0.6.4 binary (or env BOTFLOW_AFAR_HOST_BIN)
  --afar-viewer <path>    Prebuilt linux-x64 afar-viewer binary -> resources/bin/afar-viewer (or env BOTFLOW_AFAR_VIEWER_BIN)
  --allow-missing-afar-viewer  Dev-only opt-out allowing missing afar-viewer when source-lock.json exists
  --electron-dist <dir>   Linux x64 Electron runtime dir or zip (or env BOTFLOW_ELECTRON_DIST_DIR)
  --fingerprint-cache <d> BF-709 layer fingerprint cache directory
  --install-dir <dir>     Install verified AppDir to <dir> and register ~/.local/bin/botflow & .desktop
  --fast                  Fast local/hotfix pack (fast AppImage/gzip compression; or env BOTFLOW_FAST_PACK=1)
  --no-fast               Disable fast compression even if BOTFLOW_FAST_PACK=1
  --clean                 Wipe BUILD_DIR before compiling (default: keep incremental)
  --version <ver>         Frozen base semver (default: auto from CMakeLists.txt/package.json)
  --package-label <label> Explicit DAO-148 tier package label (alias: --label)
  --branch-ref <ref>      Optional branch/ref hint for DAO-148 tier resolution (alias: --branch)
  --mode <mode>           Optional build mode (dev|rc|release), validated against branch tier
  --rc-num <N>            Trunk RC number N >= 1 (default: 1)
  --short-sha             Use 7-char HEAD short SHA label on proj/* tier
  -h, --help              Show this help
EOF
}

abs_path() {
  python3 -c 'import os,sys; print(os.path.abspath(sys.argv[1]))' "$1"
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --stage-only) STAGE_ONLY=1; shift ;;
    --headless-only) HEADLESS_ONLY=1; shift ;;
    --appimage-only) APPIMAGE_ONLY=1; shift ;;
    --skip-build) SKIP_BUILD=1; shift ;;
    --stage-dir|--staging-dir) STAGING_DIR="$2"; shift 2 ;;
    --out-dir) OUT_DIR="$2"; shift 2 ;;
    --build-dir|--core-build-dir) BUILD_DIR="$2"; CORE_BUILD_DIR_EXPLICIT=1; shift 2 ;;
    --ui-dist-dir) UI_DIST_DIR="$2"; shift 2 ;;
    --shell-dist-dir) SHELL_DIST_DIR="$2"; shift 2 ;;
    --app-asar) APP_ASAR_SRC="$2"; shift 2 ;;
    --afar-host) AFAR_HOST_SRC="$2"; shift 2 ;;
    --afar-viewer) AFAR_VIEWER_SRC="$2"; shift 2 ;;
    --allow-missing-afar-viewer) ALLOW_MISSING_AFAR_VIEWER=1; shift ;;
    --electron-dist) ELECTRON_DIST_DIR="$2"; shift 2 ;;
    --fingerprint-cache) FINGERPRINT_CACHE_DIR="$2"; shift 2 ;;
    --install-dir) INSTALL_DIR="$2"; shift 2 ;;
    --fast) FAST_PACK=1; shift ;;
    --no-fast) FAST_PACK=0; shift ;;
    --clean) CLEAN_BUILD=1; shift ;;
    --version) VERSION="$2"; shift 2 ;;
    --package-label|--label) PACKAGE_LABEL="$2"; shift 2 ;;
    --branch-ref|--branch) BRANCH_REF="$2"; shift 2 ;;
    --mode) BUILD_MODE="$2"; shift 2 ;;
    --rc-num) RC_NUM="$2"; shift 2 ;;
    --short-sha) SHORT_SHA=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "[linux-pkg] ERROR: unknown argument '$1'" >&2; usage; exit 2 ;;
  esac
done

if [[ ! -f "${VERSION_LABEL_TOOL}" ]]; then
  echo "[linux-pkg] ERROR: [DAO-148] missing version SSOT resolver: ${VERSION_LABEL_TOOL}" >&2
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
echo "[linux-pkg] DAO-148 version resolved: tier=${BRANCH_TIER} branch=${BRANCH_REF} base=${VERSION} package_label=${PACKAGE_LABEL} mode=${BUILD_MODE}"

bash "${REPO_ROOT}/packaging/common/check_fresh_baseline.sh" "${REPO_ROOT}"
GIT_HEAD_SHA="$(git -C "${REPO_ROOT}" rev-parse HEAD 2>/dev/null || echo "")"
if [[ -n "${FINGERPRINT_CACHE_DIR}" && -f "${FP_TOOL}" ]]; then
  FINGERPRINT_CACHE_DIR="$(abs_path "${FINGERPRINT_CACHE_DIR}")"
  CORE_CACHE_DIR="${FINGERPRINT_CACHE_DIR}/core"
  UI_CACHE_DIR="${FINGERPRINT_CACHE_DIR}/desktop_ui"
  mkdir -p "${CORE_CACHE_DIR}" "${UI_CACHE_DIR}"
  python3 "${FP_TOOL}" \
    --repo "${REPO_ROOT}" --os linux --arch x86_64 \
    --cache-dir "${FINGERPRINT_CACHE_DIR}" --write-manifest >/dev/null
fi

OUT_DIR="$(abs_path "${OUT_DIR}")"
BUILD_DIR="$(abs_path "${BUILD_DIR}")"
[[ -n "${UI_DIST_DIR}" ]] && UI_DIST_DIR="$(abs_path "${UI_DIST_DIR}")"
[[ -n "${SHELL_DIST_DIR}" ]] && SHELL_DIST_DIR="$(abs_path "${SHELL_DIST_DIR}")"
[[ -n "${APP_ASAR_SRC}" ]] && APP_ASAR_SRC="$(abs_path "${APP_ASAR_SRC}")"
[[ -n "${AFAR_HOST_SRC}" ]] && AFAR_HOST_SRC="$(abs_path "${AFAR_HOST_SRC}")"
[[ -n "${AFAR_VIEWER_SRC}" ]] && AFAR_VIEWER_SRC="$(abs_path "${AFAR_VIEWER_SRC}")"
[[ -n "${ELECTRON_DIST_DIR}" ]] && ELECTRON_DIST_DIR="$(abs_path "${ELECTRON_DIST_DIR}")"
[[ -n "${INSTALL_DIR}" ]] && INSTALL_DIR="$(abs_path "${INSTALL_DIR}")"
if [[ -z "${STAGING_DIR}" ]]; then
  STAGING_DIR="${OUT_DIR}/BotFlow.AppDir"
else
  STAGING_DIR="$(abs_path "${STAGING_DIR}")"
fi

log() {
  echo "[linux-pkg] $*"
}

die() {
  echo "[linux-pkg] ERROR: $*" >&2
  exit 1
}

check_ldd_whitelist() {
  local bin_path="$1"
  local policy_key="${2:-allowed_shared_libs}"
  local banned_key="${3:-}"
  [[ -f "${bin_path}" ]] || die "Binary missing for ldd check: ${bin_path}"

  if ! command -v ldd >/dev/null 2>&1; then
    log "WARN: ldd not available on host OS ($(uname -s)); skipping dynamic library whitelist check for ${bin_path}"
    return 0
  fi

  log "Checking ldd standard-library whitelist (${policy_key}${banned_key:+, banned=${banned_key}}) for $(basename "${bin_path}")..."
  local ldd_out
  if ! ldd_out="$(ldd "${bin_path}" 2>&1)"; then
    if echo "${ldd_out}" | grep -qiE "not a dynamic executable|statically linked"; then
      log "$(basename "${bin_path}") is statically linked (OK)."
      return 0
    fi
    die "ldd failed on ${bin_path}: ${ldd_out}"
  fi

  if echo "${ldd_out}" | grep -q "not found"; then
    die "Missing shared library dependency in ${bin_path}:\n${ldd_out}"
  fi

  python3 - "${SPEC_PATH}" "${bin_path}" "${ldd_out}" "${policy_key}" "${banned_key}" <<'PY'
import json, re, sys
from pathlib import Path

spec = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
bin_path = sys.argv[2]
ldd_out = sys.argv[3]
policy_key = sys.argv[4]
banned_key = sys.argv[5] if len(sys.argv) > 5 else ""
linux_policy = spec.get("linux_policy", {})
if policy_key not in linux_policy and policy_key != "allowed_shared_libs":
    raise SystemExit(f"Missing linux_policy.{policy_key} in {sys.argv[1]}")
allowed = tuple(linux_policy.get(policy_key, linux_policy.get("allowed_shared_libs", [
    "linux-vdso.so", "ld-linux-x86-64.so", "libc.so", "libm.so",
    "libpthread.so", "libdl.so", "librt.so", "libresolv.so", "libgcc_s.so"
])))
banned_raw = ()
banned_lower = ()
if banned_key:
    raw_list = linux_policy.get(banned_key)
    if not isinstance(raw_list, list) or not raw_list:
        raise SystemExit(f"Missing or empty linux_policy.{banned_key} in {sys.argv[1]}")
    banned_raw = tuple(str(x) for x in raw_list)
    banned_lower = tuple(x.lower() for x in banned_raw)

banned_hits = []
violations = []
for raw_line in ldd_out.splitlines():
    line = raw_line.strip()
    if not line or "statically linked" in line or "not a dynamic executable" in line:
        continue
    m = re.match(r"^([^\s=>]+)", line)
    if not m:
        continue
    lib = Path(m.group(1)).name
    if banned_lower and any(lib.lower().startswith(pref) for pref in banned_lower):
        banned_hits.append(lib)
        continue
    if not any(lib.startswith(pref) for pref in allowed):
        violations.append(lib)

if banned_hits:
    raise SystemExit(
        f"Banned shared library dependency in {bin_path} ({banned_key}): {', '.join(banned_hits)} "
        f"(banned prefixes: {', '.join(banned_raw)})"
    )
if violations:
    raise SystemExit(
        f"Non-standard shared library dependency in {bin_path}: {', '.join(violations)} "
        f"(allowed prefixes: {', '.join(allowed)})"
    )
print(f"[linux-pkg] ldd whitelist OK for {Path(bin_path).name}")
PY
}

build_core_binaries() {
  if [[ ( -z "${FINGERPRINT_CACHE_DIR}" || "${CORE_BUILD_DIR_EXPLICIT}" -eq 1 ) && -x "${BUILD_DIR}/botflow-core" && -x "${BUILD_DIR}/botflow-cli" ]]; then
    log "Reusing compiled C11 binaries from ${BUILD_DIR}"
    return 0
  fi
  log "Building botflow-core and botflow-cli (Release)..."
  command -v cmake >/dev/null 2>&1 || die "cmake not found in PATH"
  local gen_args=()
  if command -v ninja >/dev/null 2>&1; then
    gen_args=(-G Ninja)
  fi
  local launcher_args=()
  if command -v sccache >/dev/null 2>&1; then
    launcher_args=(-DCMAKE_C_COMPILER_LAUNCHER=sccache)
  elif command -v ccache >/dev/null 2>&1; then
    launcher_args=(-DCMAKE_C_COMPILER_LAUNCHER=ccache)
  fi
  cmake -S "${REPO_ROOT}" -B "${BUILD_DIR}" ${gen_args[@]+"${gen_args[@]}"} ${launcher_args[@]+"${launcher_args[@]}"} -DCMAKE_BUILD_TYPE=Release
  cmake --build "${BUILD_DIR}" --target botflow-core botflow-cli --parallel
}

pnpm_install_if_needed() {
  local work_dir="$1"
  local lock_file="${work_dir}/pnpm-lock.yaml"
  local installed_lock="${work_dir}/node_modules/.pnpm/lock.yaml"
  if [[ -f "${lock_file}" && -f "${installed_lock}" ]] && cmp -s "${lock_file}" "${installed_lock}"; then
    log "Skipping pnpm install in ${work_dir} (lockfile unchanged)"
    return 0
  fi
  (cd "${work_dir}" && pnpm install --frozen-lockfile --prefer-offline)
}

resolve_electron_runtime_dir() {
  local cand=""
  if [[ -n "${ELECTRON_DIST_DIR}" ]]; then
    if [[ -d "${ELECTRON_DIST_DIR}" && -x "${ELECTRON_DIST_DIR}/electron" ]]; then
      echo "${ELECTRON_DIST_DIR}"
      return 0
    elif [[ -f "${ELECTRON_DIST_DIR}" && "${ELECTRON_DIST_DIR}" == *.zip ]]; then
      cand="${ELECTRON_DIST_DIR}"
    else
      die "--electron-dist '${ELECTRON_DIST_DIR}' is neither a valid Electron dist directory nor a .zip archive"
    fi
  fi

  if [[ -z "${cand}" ]]; then
    for dir in \
      "${REPO_ROOT}/clients/desktop/shell/node_modules/electron/dist" \
      "${REPO_ROOT}/clients/desktop/node_modules/electron/dist" \
      "${REPO_ROOT}/node_modules/electron/dist"; do
      if [[ -d "${dir}" && -x "${dir}/electron" ]]; then
        echo "${dir}"
        return 0
      fi
    done
    if [[ -d "${HOME}/.cache/electron" ]]; then
      cand="$(find "${HOME}/.cache/electron" -maxdepth 3 -type f -name 'electron-v*-linux-x64.zip' 2>/dev/null | sort -r | head -n 1 || true)"
    fi
  fi

  if [[ -n "${cand}" && -f "${cand}" ]]; then
    local extract_dir="${OUT_DIR}/_electron_cache_dist"
    rm -rf "${extract_dir}"
    mkdir -p "${extract_dir}"
    log "Extracting cached Electron Linux x64 archive '${cand}'..." >&2
    python3 - "${cand}" "${extract_dir}" <<'PY'
import os, sys, zipfile
zip_path, dst = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(zip_path, "r") as zf:
    for info in zf.infolist():
        target = os.path.join(dst, info.filename)
        mode = (info.external_attr >> 16) & 0o7777
        if (info.external_attr >> 16) & 0o170000 == 0o120000:
            link_target = zf.read(info).decode("utf-8")
            os.makedirs(os.path.dirname(target), exist_ok=True)
            if os.path.lexists(target):
                os.unlink(target)
            os.symlink(link_target, target)
        else:
            zf.extract(info, dst)
            if mode and not info.is_dir():
                os.chmod(target, mode)
PY
    [[ -x "${extract_dir}/electron" ]] || chmod 755 "${extract_dir}/electron"
    echo "${extract_dir}"
    return 0
  fi
  return 1
}

embed_electron_runtime() {
  local appdir="$1"
  local el_dir=""
  if ! el_dir="$(resolve_electron_runtime_dir)"; then
    die "Electron Linux x64 runtime not found. Pass --electron-dist <dir|zip>, set BOTFLOW_ELECTRON_DIST_DIR, or cache electron-v*-linux-x64.zip in ~/.cache/electron"
  fi
  log "Embedding Electron Linux x64 runtime from '${el_dir}' -> '${appdir}'..."
  cp -a "${el_dir}/." "${appdir}/"
  if [[ -f "${appdir}/electron" ]]; then
    mv -f "${appdir}/electron" "${appdir}/botflow"
  fi
  chmod 755 "${appdir}/botflow"
  rm -f "${appdir}/resources/default_app.asar"
}

pack_asar_python() {
  local src_dir="$1"
  local out_asar="$2"
  python3 - "${src_dir}" "${out_asar}" <<'PY'
import json, os, stat, struct, sys
from pathlib import Path

src = Path(sys.argv[1]).resolve()
out = Path(sys.argv[2]).resolve()
blobs = []
offset = 0

def walk_dir(d: Path):
    global offset
    files = {}
    for entry in sorted(d.iterdir(), key=lambda p: p.name):
        if entry.is_dir():
            files[entry.name] = walk_dir(entry)
        elif entry.is_file():
            raw = entry.read_bytes()
            node = {"size": len(raw), "offset": str(offset)}
            if os.access(entry, os.X_OK) and (entry.stat().st_mode & stat.S_IXUSR):
                node["executable"] = True
            files[entry.name] = node
            blobs.append(raw)
            offset += len(raw)
    return {"files": files}

header = walk_dir(src)
header_bytes = json.dumps(header, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
str_len = len(header_bytes)
pad = (4 - (str_len % 4)) % 4
header_padded = header_bytes + (b"\x00" * pad)
# Chromium Pickle format:
#   outer pickle: payload_size(4) = 4 + inner_total_len
#   inner pickle: payload_size(4) = 4 + len(header_padded), str_len(4), header_padded
inner_payload_size = 4 + len(header_padded)
outer_payload_size = 4 + inner_payload_size
preamble = struct.pack("<IIII", 4, outer_payload_size, inner_payload_size, str_len)

out.parent.mkdir(parents=True, exist_ok=True)
with out.open("wb") as f:
    f.write(preamble)
    f.write(header_padded)
    for b in blobs:
        f.write(b)
print(f"[linux-pkg] Packed {out} via Python ASAR packer ({len(blobs)} files, {offset} payload bytes)")
PY
}

verify_app_asar() {
  local asar_path="$1"
  local expected_ver="$2"
  [[ -f "${asar_path}" ]] || die "Missing packaged archive: ${asar_path}"
  python3 - "${asar_path}" "${expected_ver}" <<'PY'
import json, struct, sys

asar_path, expected_ver = sys.argv[1], sys.argv[2]
with open(asar_path, "rb") as f:
    raw = f.read(16)
    if len(raw) < 16:
        raise SystemExit("app.asar header truncated")
    _, header_size, _, json_size = struct.unpack("<IIII", raw)
    header_json = f.read(json_size).decode("utf-8")
    header = json.loads(header_json)
    data_offset = 8 + header_size

    def lookup(rel):
        node = header
        for part in rel.split("/"):
            files = node.get("files") if isinstance(node, dict) else None
            if not isinstance(files, dict) or part not in files:
                return None
            node = files[part]
        return node

    for req in ("package.json", "ui/index.html", "shell/common/electron-entry.js", "shell/common/preload-entry.cjs"):
        entry = lookup(req)
        if not isinstance(entry, dict) or "size" not in entry:
            raise SystemExit(f"app.asar missing required file: {req}")

    if lookup("shell/test") is not None:
        raise SystemExit("app.asar must not contain shell/test")
    shell_node = lookup("shell") or {}
    for name in (shell_node.get("files") or {}).keys():
        if name.startswith("vitest.config"):
            raise SystemExit(f"app.asar must not contain shell/{name}")

    pkg_entry = lookup("package.json")
    f.seek(data_offset + int(pkg_entry["offset"]))
    pkg = json.loads(f.read(int(pkg_entry["size"])).decode("utf-8"))
    if pkg.get("name") != "botflow-desktop":
        raise SystemExit(f"app.asar package.json name mismatch: {pkg.get('name')!r}")
    if pkg.get("productName") != "BotFlow":
        raise SystemExit(f"app.asar package.json productName mismatch: {pkg.get('productName')!r}")
    if pkg.get("type") != "module":
        raise SystemExit(f"app.asar package.json type mismatch: {pkg.get('type')!r}")
    if pkg.get("main") != "shell/common/electron-entry.js":
        raise SystemExit(f"app.asar package.json main mismatch: {pkg.get('main')!r}")
    if expected_ver and pkg.get("version") != expected_ver:
        raise SystemExit(f"app.asar package.json version mismatch: {pkg.get('version')!r} != {expected_ver!r}")

print("[linux-pkg] app.asar self-check PASS (botflow-desktop, BotFlow, ui/index.html, electron-entry.js, preload-entry.cjs, 0 test artifacts)")
PY
}

build_electron_asar() {
  local target_asar="$1"
  if [[ -n "${APP_ASAR_SRC}" ]]; then
    [[ -f "${APP_ASAR_SRC}" ]] || die "Prebuilt --app-asar not found: ${APP_ASAR_SRC}"
    cp "${APP_ASAR_SRC}" "${target_asar}"
    verify_app_asar "${target_asar}" "${VERSION}"
    return 0
  fi

  if [[ -n "${FINGERPRINT_CACHE_DIR}" && -f "${FP_TOOL}" ]]; then
    if python3 "${FP_TOOL}" \
      --repo "${REPO_ROOT}" --os linux --arch x86_64 \
      --check-cache desktop_ui --cache-dir "${FINGERPRINT_CACHE_DIR}" --artifact-dir "${UI_CACHE_DIR}" \
      --require-artifact app.asar; then
      log "CACHE_HIT_REUSE layer=desktop_ui dir=${UI_CACHE_DIR}"
      cp "${UI_CACHE_DIR}/app.asar" "${target_asar}"
      verify_app_asar "${target_asar}" "${VERSION}"
      return 0
    else
      log "CACHE_MISS_REBUILD layer=desktop_ui dir=${UI_CACHE_DIR}"
    fi
  fi

  local ui_dir="${REPO_ROOT}/packages/ui"
  local shell_dir="${REPO_ROOT}/clients/desktop/shell"
  local ui_dist="${UI_DIST_DIR:-${ui_dir}/dist}"
  local shell_dist="${SHELL_DIST_DIR:-${shell_dir}/dist}"

  if [[ -z "${UI_DIST_DIR}" ]]; then
    log "Building desktop UI..."
    if command -v pnpm >/dev/null 2>&1; then
      if [[ -f "${REPO_ROOT}/pnpm-workspace.yaml" ]]; then
        pnpm_install_if_needed "${REPO_ROOT}"
        (cd "${REPO_ROOT}" && pnpm --dir packages/ui run build)
      else
        pnpm_install_if_needed "${ui_dir}"
        (cd "${ui_dir}" && pnpm build)
      fi
    elif command -v npm >/dev/null 2>&1; then
      (cd "${ui_dir}" && npm run build)
    else
      die "Neither pnpm nor npm found to build Desktop UI; pass --ui-dist-dir <dir> or --app-asar <path>"
    fi
  fi
  if [[ -z "${SHELL_DIST_DIR}" ]]; then
    log "Building Electron desktop shell..."
    if command -v pnpm >/dev/null 2>&1; then
      if [[ -f "${REPO_ROOT}/pnpm-workspace.yaml" ]]; then
        pnpm_install_if_needed "${REPO_ROOT}"
        (cd "${shell_dir}" && pnpm build)
      else
        pnpm_install_if_needed "${shell_dir}"
        (cd "${shell_dir}" && pnpm build)
      fi
    elif command -v npm >/dev/null 2>&1; then
      (cd "${shell_dir}" && npm run build)
    else
      die "Neither pnpm nor npm found to build Desktop Shell; pass --shell-dist-dir <dir> or --app-asar <path>"
    fi
  fi

  [[ -f "${ui_dist}/index.html" ]] || die "Missing Desktop UI dist index.html at ${ui_dist}"
  [[ -f "${shell_dist}/common/electron-entry.js" ]] || die "Missing Desktop Shell dist common/electron-entry.js at ${shell_dist}"

  local asar_stage="${BUILD_DIR}/asar_stage"
  rm -rf "${asar_stage}"
  mkdir -p "${asar_stage}/ui" "${asar_stage}/shell"
  cp -R "${ui_dist}/." "${asar_stage}/ui/"
  cp -R "${shell_dist}/." "${asar_stage}/shell/"
  rm -rf "${asar_stage}/shell/test" "${asar_stage}/shell/vitest.config."*

  if [[ -f "${shell_dir}/common/preload-entry.cjs" ]]; then
    mkdir -p "${asar_stage}/shell/common"
    cp "${shell_dir}/common/preload-entry.cjs" "${asar_stage}/shell/common/preload-entry.cjs"
  fi
  if [[ ! -f "${asar_stage}/shell/main.js" && -f "${asar_stage}/shell/common/main.js" ]]; then
    cat > "${asar_stage}/shell/main.js" <<'EOF'
// BotFlow Desktop Shell canonical entrypoint wrapper (Linux x64 bundle).
export * from './common/main.js';
EOF
  fi

  cat > "${asar_stage}/package.json" <<EOF
{
  "name": "botflow-desktop",
  "productName": "BotFlow",
  "version": "${VERSION}",
  "private": true,
  "type": "module",
  "main": "shell/common/electron-entry.js"
}
EOF

  if command -v asar >/dev/null 2>&1; then
    asar pack "${asar_stage}" "${target_asar}"
  elif command -v npx >/dev/null 2>&1; then
    npx --yes @electron/asar pack "${asar_stage}" "${target_asar}"
  else
    pack_asar_python "${asar_stage}" "${target_asar}"
  fi
  rm -rf "${asar_stage}"
  verify_app_asar "${target_asar}" "${VERSION}"
  if [[ -n "${FINGERPRINT_CACHE_DIR}" && -f "${FP_TOOL}" ]]; then
    mkdir -p "${UI_CACHE_DIR}"
    cp "${target_asar}" "${UI_CACHE_DIR}/app.asar"
    python3 "${FP_TOOL}" \
      --repo "${REPO_ROOT}" --os linux --arch x86_64 \
      --write-sidecar desktop_ui --cache-dir "${FINGERPRINT_CACHE_DIR}" \
      --artifact "${UI_CACHE_DIR}/app.asar"
  fi
}

install_linux_icons() {
  local appdir="$1"
  [[ -f "${ICON_SRC}" ]] || die "Missing Linux product icon: ${ICON_SRC}"
  mkdir -p "${appdir}/resources/icons" "${appdir}/usr/share/icons/hicolor/256x256/apps"
  cp "${ICON_SRC}" "${appdir}/resources/icons/botflow-256.png"
  cp "${ICON_SRC}" "${appdir}/botflow.png"
  cp "${ICON_SRC}" "${appdir}/usr/share/icons/hicolor/256x256/apps/botflow.png"
  chmod 644 \
    "${appdir}/resources/icons/botflow-256.png" \
    "${appdir}/botflow.png" \
    "${appdir}/usr/share/icons/hicolor/256x256/apps/botflow.png"
}

write_apprun_and_desktop() {
  local appdir="$1"
  mkdir -p "${appdir}/usr/bin"

  cat > "${appdir}/AppRun" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
export COPYFILE_DISABLE=1

# Immutable mounted APPDIR root; never load binaries from external directories.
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
  if gdbus call --session --dest org.freedesktop.DBus --object-path /org/freedesktop/DBus \
      --method org.freedesktop.DBus.NameHasOwner org.kde.StatusNotifierWatcher 2>/dev/null | grep -q "true"; then
    export XDG_STATUS_NOTIFIER=1
  fi
fi

# Keep --ozone-platform-hint=auto on Wayland (preserving crisp fractional scaling);
# respect explicit BOTFLOW_OZONE_PLATFORM (x11/wayland/auto) or caller --ozone-platform* CLI args.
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

ELECTRON_BIN="${HERE}/botflow"
if [[ ! -x "${ELECTRON_BIN}" && -x "${HERE}/usr/bin/botflow" ]]; then
  ELECTRON_BIN="${HERE}/usr/bin/botflow"
fi

exec "${ELECTRON_BIN}" "${EXTRA_FLAGS[@]}" "$@"
EOF
  chmod +x "${appdir}/AppRun"

  cat > "${appdir}/BotFlow.desktop" <<'EOF'
[Desktop Entry]
Name=BotFlow
Comment=BotFlow Phase 3 Multi-Agent Desktop Workspace
Exec=AppRun %U
Icon=botflow
Type=Application
Categories=Development;Utility;
Terminal=false
StartupWMClass=botflow-desktop
EOF
}

install_desktop_bundle() {
  local appdir="$1"
  local target_dir="$2"
  log "Installing Linux Desktop bundle -> ${target_dir}..."
  rm -rf "${target_dir}"
  mkdir -p "${target_dir}" "${HOME}/.local/bin" "${HOME}/.local/share/applications" "${HOME}/.local/share/icons/hicolor/256x256/apps"
  cp -a "${appdir}/." "${target_dir}/"
  ln -sfn "${target_dir}/AppRun" "${HOME}/.local/bin/botflow"
  cp "${target_dir}/resources/icons/botflow-256.png" "${HOME}/.local/share/icons/hicolor/256x256/apps/botflow.png"
  cat > "${HOME}/.local/share/applications/botflow.desktop" <<EOF
[Desktop Entry]
Name=BotFlow
Comment=BotFlow Phase 3 Multi-Agent Desktop Workspace
Exec=${target_dir}/AppRun %U
Icon=${target_dir}/resources/icons/botflow-256.png
Type=Application
Categories=Development;Utility;
Terminal=false
StartupWMClass=botflow-desktop
EOF
  chmod 644 "${HOME}/.local/share/applications/botflow.desktop"
  mkdir -p "${HOME}/.config/systemd/user"
  cat > "${HOME}/.config/systemd/user/botflow-desktop.service" <<EOF
[Unit]
Description=BotFlow Desktop Workspace (Linux Electron User Service)
After=graphical-session.target network-online.target
PartOf=graphical-session.target

[Service]
Type=simple
WorkingDirectory=${HOME}
ExecStart=${target_dir}/AppRun
KillMode=mixed
KillSignal=SIGTERM
TimeoutStopSec=15s
SuccessExitStatus=0 143
Restart=on-failure
RestartSec=3s
StartLimitIntervalSec=60
StartLimitBurst=5
StandardOutput=journal
StandardError=journal

[Install]
WantedBy=graphical-session.target
EOF
  chmod 644 "${HOME}/.config/systemd/user/botflow-desktop.service"
  log "Installed launcher: ${HOME}/.local/bin/botflow, ${HOME}/.local/share/applications/botflow.desktop, and ${HOME}/.config/systemd/user/botflow-desktop.service (KillMode=mixed)"
}

generate_manifest_from_spec() {
  local spec_file="$1"
  local base_dir="$2"
  local version="$3"

  python3 - "${spec_file}" "${base_dir}" "${version}" "${GIT_HEAD_SHA}" "${PACKAGE_LABEL}" "${BRANCH_TIER}" "${BRANCH_REF}" <<'PY'
import datetime, hashlib, json, os, sys
from pathlib import Path

spec = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
base = Path(sys.argv[2])
version = sys.argv[3]
git_sha = sys.argv[4]
package_label = sys.argv[5] if len(sys.argv) > 5 else version
branch_tier = sys.argv[6] if len(sys.argv) > 6 else ""
branch_ref = sys.argv[7] if len(sys.argv) > 7 else ""
manifest_rel = spec.get("release_manifest", "release-manifest.json")

files_map = {}
missing = []
for entry in spec.get("required_entries", []):
    rel = entry["path"]
    fp = base / rel
    if not fp.is_file():
        missing.append(rel)
        continue
    h = hashlib.sha256()
    with fp.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    files_map[rel] = h.hexdigest()

if missing:
    raise SystemExit(f"Missing required entries in '{base}': {', '.join(missing)}")
for opt_rel in ("resources/bin/afar-viewer", "resources/bin/afar-viewer.sha256"):
    opt_fp = base / opt_rel
    if opt_fp.is_file():
        files_map[opt_rel] = hashlib.sha256(opt_fp.read_bytes()).hexdigest()

for entry in spec.get("optional_entries", []):
    rel = entry["path"]
    fp = base / rel
    if not fp.is_file():
        continue
    h = hashlib.sha256()
    with fp.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    files_map[rel] = h.hexdigest()

out_path = base / manifest_rel
out_path.parent.mkdir(parents=True, exist_ok=True)
sde = os.environ.get("SOURCE_DATE_EPOCH", "").strip()
if sde:
    gen_dt = datetime.datetime.fromtimestamp(int(sde), datetime.timezone.utc)
else:
    gen_dt = datetime.datetime.now(datetime.timezone.utc)
payload = {
    "platform": spec.get("platform", "linux-x64"),
    "version": version,
    "package_label": package_label,
    "branch_tier": branch_tier,
    "branch_ref": branch_ref,
    "git_sha": git_sha,
    "generated_at": gen_dt.strftime("%Y-%m-%dT%H:%M:%SZ"),
    "files": files_map,
}
cua_meta_path = base / ".cua_driver_meta.json"
if "resources/bin/cua-driver" in files_map:
    cua_info = {
        "version": "",
        "probed_version": "",
        "path": "resources/bin/cua-driver",
        "sha256": files_map["resources/bin/cua-driver"],
        "license": "MIT",
    }
    if cua_meta_path.is_file():
        raw_cua = json.loads(cua_meta_path.read_text(encoding="utf-8"))
        cua_info["version"] = raw_cua.get("version", "")
        cua_info["probed_version"] = raw_cua.get("probed_version", "")
        cua_info["license"] = raw_cua.get("license", "MIT")
        cua_meta_path.unlink(missing_ok=True)
    payload["cua_driver"] = cua_info
afar_meta_path = base / ".afar_host_meta.json"
if "resources/bin/afar-host" in files_map:
    afar_info = {
        "version": "0.6.4",
        "protocol": "af_direct_proto_v6",
        "path": "resources/bin/afar-host",
        "sha256_sidecar": "resources/bin/afar-host.sha256",
        "sha256": files_map["resources/bin/afar-host"],
        "license": "Apache-2.0",
    }
    if afar_meta_path.is_file():
        raw_afar = json.loads(afar_meta_path.read_text(encoding="utf-8"))
        afar_info["version"] = raw_afar.get("version", "0.6.4")
        afar_info["protocol"] = raw_afar.get("protocol", "af_direct_proto_v6")
        afar_info["license"] = raw_afar.get("license", "Apache-2.0")
        afar_meta_path.unlink(missing_ok=True)
    payload["afar_host"] = afar_info
out_path.write_text(json.dumps(payload, indent=2, sort_keys=True) + "\n", encoding="utf-8")
print(f"[linux-pkg] Wrote {out_path} ({len(files_map)} entries)")
PY
}

verify_headless_tarball() {
  local tar_path="$1"
  log "Verifying headless server tarball against manifest.headless.spec.json..."
  python3 - "${HEADLESS_SPEC_PATH}" "${tar_path}" "${VERSION}" <<'PY'
import hashlib, json, sys, tarfile
from pathlib import Path

spec = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
tar_path = Path(sys.argv[2])
expected_ver = sys.argv[3]
manifest_rel = spec.get("release_manifest", "release-manifest.json")

entries = {}
with tarfile.open(tar_path, "r:gz") as tf:
    for mem in tf.getmembers():
        if mem.isfile():
            fobj = tf.extractfile(mem)
            if fobj is not None:
                entries[mem.name.lstrip("./")] = fobj.read()

if manifest_rel not in entries:
    raise SystemExit(f"Headless archive missing '{manifest_rel}'")
rm = json.loads(entries[manifest_rel].decode("utf-8"))
if rm.get("version") != expected_ver:
    raise SystemExit(f"Version mismatch: got {rm.get('version')}, expected {expected_ver}")

rm_files = rm.get("files", {})
for req in spec.get("required_entries", []):
    rel = req["path"]
    if rel not in entries:
        raise SystemExit(f"Headless archive missing required entry '{rel}'")
    raw = entries[rel]
    if len(raw) < int(req.get("min_bytes", 1)):
        raise SystemExit(f"Entry '{rel}' smaller than min_bytes ({len(raw)} < {req['min_bytes']})")
    if req.get("arch") == "elf-x86-64":
        if len(raw) < 20 or raw[:4] != b"\x7fELF" or int.from_bytes(raw[18:20], "little") != 0x003E:
            raise SystemExit(f"Entry '{rel}' is not a valid ELF x86-64 binary")
    actual_sha = hashlib.sha256(raw).hexdigest()
    if rm_files.get(rel) != actual_sha:
        raise SystemExit(f"SHA-256 mismatch for '{rel}' in headless archive")

print(f"[linux-pkg] Headless archive verified OK ({len(spec['required_entries'])} entries): {tar_path}")
PY
}

assemble_headless_package() {
  local core_bin="$1"
  local cli_bin="$2"

  local headless_stage="${OUT_DIR}/headless-staging"
  local headless_tar="${OUT_DIR}/botflow-core-${PACKAGE_LABEL}-linux-x64.tar.gz"
  rm -rf "${headless_stage}"
  mkdir -p "${headless_stage}/bin" "${headless_stage}/certs" "${headless_stage}/systemd"

  cp "${core_bin}" "${headless_stage}/bin/botflow-core"
  cp "${cli_bin}" "${headless_stage}/bin/botflow-cli"
  chmod +x "${headless_stage}/bin/botflow-core" "${headless_stage}/bin/botflow-cli"
  cp "${CACERT_SRC}" "${headless_stage}/certs/cacert.pem"
  chmod 644 "${headless_stage}/certs/cacert.pem"
  cp "${SERVICE_TEMPLATE}" "${headless_stage}/systemd/botflow-core.service"

  check_ldd_whitelist "${headless_stage}/bin/botflow-core"
  check_ldd_whitelist "${headless_stage}/bin/botflow-cli"

  if [[ "$(uname -s)" == "Linux" && "$(uname -m)" == "x86_64" ]]; then
    log "Running headless display-free smoke check (DISPLAY/WAYLAND_DISPLAY unset)..."
    env -u DISPLAY -u WAYLAND_DISPLAY "${headless_stage}/bin/botflow-core" --headless --version >/dev/null
    env -u DISPLAY -u WAYLAND_DISPLAY "${headless_stage}/bin/botflow-cli" --version >/dev/null || true
  fi

  generate_manifest_from_spec "${HEADLESS_SPEC_PATH}" "${headless_stage}" "${VERSION}"
  if [[ -n "${SOURCE_DATE_EPOCH:-}" ]]; then
    if tar --version 2>/dev/null | grep -qi gnu; then
      tar -C "${headless_stage}" \
        --sort=name \
        --mtime="@${SOURCE_DATE_EPOCH}" \
        --owner=0 --group=0 --numeric-owner \
        -cf - bin certs systemd release-manifest.json | gzip -n > "${headless_tar}"
    else
      python3 - "${headless_stage}" "${headless_tar}" "${SOURCE_DATE_EPOCH}" <<'PY'
import gzip, os, stat, sys, tarfile
from pathlib import Path

stage = Path(sys.argv[1])
out_tar = Path(sys.argv[2])
mtime = int(sys.argv[3])
roots = ["bin", "certs", "systemd", "release-manifest.json"]

entries = []
for root in sorted(roots):
    p = stage / root
    if not p.exists():
        continue
    if p.is_dir():
        for dirpath, dirnames, filenames in os.walk(p):
            dirnames.sort()
            filenames.sort()
            dp = Path(dirpath)
            entries.append(dp)
            for fn in filenames:
                entries.append(dp / fn)
    else:
        entries.append(p)

entries.sort(key=lambda x: x.relative_to(stage).as_posix())
with out_tar.open("wb") as raw_f:
    with gzip.GzipFile(filename="", mode="wb", fileobj=raw_f, mtime=mtime) as gz_f:
        with tarfile.open(fileobj=gz_f, mode="w", format=tarfile.GNU_FORMAT) as tf:
            for item in entries:
                rel = item.relative_to(stage).as_posix()
                st = item.lstat()
                ti = tf.gettarinfo(str(item), arcname=rel)
                ti.uid = 0
                ti.gid = 0
                ti.uname = ""
                ti.gname = ""
                ti.mtime = mtime
                ti.mode = stat.S_IMODE(st.st_mode)
                if item.is_file():
                    with item.open("rb") as fh:
                        tf.addfile(ti, fh)
                else:
                    tf.addfile(ti)
PY
    fi
  else
    if [[ "${FAST_PACK}" -eq 1 ]]; then
      GZIP=-1 COPYFILE_DISABLE=1 tar -C "${headless_stage}" -czf "${headless_tar}" bin certs systemd release-manifest.json
    else
      COPYFILE_DISABLE=1 tar -C "${headless_stage}" -czf "${headless_tar}" bin certs systemd release-manifest.json
    fi
  fi
  verify_headless_tarball "${headless_tar}"
  log "Headless server tarball ready: ${headless_tar}"
}

main() {
  [[ -f "${SPEC_PATH}" ]] || die "Missing spec file: ${SPEC_PATH}"
  [[ -f "${HEADLESS_SPEC_PATH}" ]] || die "Missing headless spec file: ${HEADLESS_SPEC_PATH}"
  [[ -f "${SERVICE_TEMPLATE}" ]] || die "Missing systemd unit template: ${SERVICE_TEMPLATE}"
  [[ -f "${CACERT_SRC}" ]] || die "Missing bundled CA certificates: ${CACERT_SRC}"

  mkdir -p "${OUT_DIR}"
  log "Mode: fast=${FAST_PACK} clean=${CLEAN_BUILD}"

  if [[ "${SKIP_BUILD}" -eq 0 && "${STAGE_ONLY}" -eq 0 ]]; then
    local t_phase=${SECONDS}
    if [[ "${CLEAN_BUILD}" -eq 1 && -n "${BUILD_DIR}" ]]; then
      log "--clean active: removing ${BUILD_DIR}"
      rm -rf "${BUILD_DIR}"
    fi
    local src_core_bin="${BUILD_DIR}/botflow-core"
    local src_cli_bin="${BUILD_DIR}/botflow-cli"
    if [[ -n "${FINGERPRINT_CACHE_DIR}" && -f "${FP_TOOL}" ]]; then
      if python3 "${FP_TOOL}" \
        --repo "${REPO_ROOT}" --os linux --arch x86_64 \
        --check-cache core --cache-dir "${FINGERPRINT_CACHE_DIR}" --artifact-dir "${CORE_CACHE_DIR}" \
        --require-artifact botflow-core --require-artifact botflow-cli; then
        CORE_CACHE_HIT=1
        log "CACHE_HIT_REUSE layer=core dir=${CORE_CACHE_DIR}"
        src_core_bin="${CORE_CACHE_DIR}/botflow-core"
        src_cli_bin="${CORE_CACHE_DIR}/botflow-cli"
      else
        CORE_CACHE_HIT=0
        log "CACHE_MISS_REBUILD layer=core dir=${CORE_CACHE_DIR}"
      fi
    fi

    if [[ "${CORE_CACHE_HIT}" -eq 0 ]]; then
      build_core_binaries
      if [[ -n "${FINGERPRINT_CACHE_DIR}" && -f "${FP_TOOL}" ]]; then
        mkdir -p "${CORE_CACHE_DIR}"
        cp "${BUILD_DIR}/botflow-core" "${CORE_CACHE_DIR}/botflow-core"
        cp "${BUILD_DIR}/botflow-cli" "${CORE_CACHE_DIR}/botflow-cli"
        chmod +x "${CORE_CACHE_DIR}/botflow-core" "${CORE_CACHE_DIR}/botflow-cli"
        python3 "${FP_TOOL}" \
          --repo "${REPO_ROOT}" --os linux --arch x86_64 \
          --write-sidecar core --cache-dir "${FINGERPRINT_CACHE_DIR}" \
          --artifact "${CORE_CACHE_DIR}/botflow-core" \
          --artifact "${CORE_CACHE_DIR}/botflow-cli"
      fi
    fi
    T_CORE=$((SECONDS - t_phase))
    t_phase=${SECONDS}

    if [[ "${HEADLESS_ONLY}" -eq 0 ]]; then
      rm -rf "${STAGING_DIR}"
      mkdir -p "${STAGING_DIR}"
      embed_electron_runtime "${STAGING_DIR}"
    fi
    mkdir -p "${STAGING_DIR}/resources/bin" "${STAGING_DIR}/resources/certs"
    cp "${src_core_bin}" "${STAGING_DIR}/resources/bin/botflow-core"
    cp "${src_cli_bin}" "${STAGING_DIR}/resources/bin/botflow-cli"
    cp "${CACERT_SRC}" "${STAGING_DIR}/resources/certs/cacert.pem"
    chmod 644 "${STAGING_DIR}/resources/certs/cacert.pem"
    chmod +x \
      "${STAGING_DIR}/resources/bin/botflow-core" \
      "${STAGING_DIR}/resources/bin/botflow-cli"

    if [[ "${HEADLESS_ONLY}" -eq 0 ]]; then
      local cua_args=(--platform linux-x64 --out "${STAGING_DIR}/resources/bin/cua-driver" --meta-out "${STAGING_DIR}/.cua_driver_meta.json")
      if [[ -n "${BOTFLOW_CUA_LOCAL_CACHE:-}" ]]; then
        cua_args+=(--local-cache "${BOTFLOW_CUA_LOCAL_CACHE}")
      fi
      python3 "${REPO_ROOT}/tools/stage_cua_driver.py" "${cua_args[@]}" >/dev/null
      chmod +x "${STAGING_DIR}/resources/bin/cua-driver"
      # BF-823: Stage & fail-closed verify linux-x64 afar-host v0.6.4 -> resources/bin/afar-host (+ .sha256)
      if [[ -z "${AFAR_HOST_SRC}" ]]; then
        for cand in \
          "${BUILD_DIR}/afar-host" \
          "${BUILD_DIR}/bin/afar-host" \
          "${REPO_ROOT}/third/afar-host/bin/linux-x64/afar-host" \
          "${REPO_ROOT}/third/afar-host/linux-x64/afar-host"; do
          if [[ -f "${cand}" ]]; then
            AFAR_HOST_SRC="${cand}"
            break
          fi
        done
      fi
      [[ -n "${AFAR_HOST_SRC}" && -f "${AFAR_HOST_SRC}" ]] || die "Missing linux-x64 afar-host binary (v0.6.4). Pass --afar-host <path> or set BOTFLOW_AFAR_HOST_BIN"
      python3 "${REPO_ROOT}/tools/stage_afar_host.py" \
        --lock "${REPO_ROOT}/third/afar-host/source-lock.json" \
        --platform linux-x64 \
        --src "${AFAR_HOST_SRC}" \
        --out "${STAGING_DIR}/resources/bin/afar-host" \
        --meta-out "${STAGING_DIR}/.afar_host_meta.json" >/dev/null
      chmod 755 "${STAGING_DIR}/resources/bin/afar-host"
      chmod 644 "${STAGING_DIR}/resources/bin/afar-host.sha256"

      # BF-823 R3 / BF-1066 / BE-AUD-04: Fail-closed SHA-256 verify & stage linux-x64 afar-viewer -> resources/bin/afar-viewer (+ .sha256)
      local afar_viewer_lock="${REPO_ROOT}/third/afar-viewer/source-lock.json"
      local afar_viewer_explicit=0
      [[ -n "${AFAR_VIEWER_SRC}" ]] && afar_viewer_explicit=1
      if [[ -z "${AFAR_VIEWER_SRC}" ]]; then
        for vcand in \
          "${REPO_ROOT}/third/afar-viewer/bin/linux-x64/afar-viewer" \
          "${REPO_ROOT}/third/afar-viewer/linux-x64/afar-viewer" \
          "${BUILD_DIR}/afar-viewer" \
          "${BUILD_DIR}/bin/afar-viewer"; do
          if [[ -f "${vcand}" ]]; then
            AFAR_VIEWER_SRC="${vcand}"
            break
          fi
        done
      fi
      if [[ -n "${AFAR_VIEWER_SRC}" ]]; then
        [[ -f "${AFAR_VIEWER_SRC}" ]] || die "[BE-AUD-04] Missing afar-viewer binary at --afar-viewer: ${AFAR_VIEWER_SRC}"
        [[ -f "${afar_viewer_lock}" ]] || die "[BE-AUD-04] Missing afar-viewer lock file: ${afar_viewer_lock}"
        python3 "${REPO_ROOT}/tools/stage_afar_host.py" \
          --lock "${afar_viewer_lock}" \
          --platform linux-x64 \
          --src "${AFAR_VIEWER_SRC}" \
          --out "${STAGING_DIR}/resources/bin/afar-viewer" >/dev/null
        chmod 755 "${STAGING_DIR}/resources/bin/afar-viewer"
        chmod 644 "${STAGING_DIR}/resources/bin/afar-viewer.sha256"
      elif [[ -f "${afar_viewer_lock}" ]]; then
        if [[ "${ALLOW_MISSING_AFAR_VIEWER}" -eq 1 ]]; then
          log "WARN: [BE-AUD-04] --allow-missing-afar-viewer active; skipping linux-x64 afar-viewer"
        else
          die "[BE-AUD-04] Missing linux-x64 afar-viewer binary (locked by third/afar-viewer/source-lock.json). Pass --afar-viewer <path>, set BOTFLOW_AFAR_VIEWER_BIN, or pass --allow-missing-afar-viewer (dev only)."
        fi
      elif [[ "${afar_viewer_explicit}" -eq 1 ]]; then
        die "[BE-AUD-04] Explicit afar-viewer requested but missing lock file: ${afar_viewer_lock}"
      else
        log "WARN: third/afar-viewer/source-lock.json absent and no afar-viewer supplied; skipping afar-viewer"
      fi
      install_linux_icons "${STAGING_DIR}"
      build_electron_asar "${STAGING_DIR}/resources/app.asar"
      rm -rf "${STAGING_DIR}/resources/plugins"
      if [[ -d "${REPO_ROOT}/clients/desktop/plugins" ]]; then
        mkdir -p "${STAGING_DIR}/resources/plugins"
        cp -R "${REPO_ROOT}/clients/desktop/plugins/." "${STAGING_DIR}/resources/plugins/"
        rm -rf "${STAGING_DIR}/resources/plugins/workspace-notes"
      fi
    fi
    T_UI=$((SECONDS - t_phase))
  else
    mkdir -p "${STAGING_DIR}/resources/bin" "${STAGING_DIR}/resources/certs"
  fi

  local core_bin="${STAGING_DIR}/resources/bin/botflow-core"
  local cli_bin="${STAGING_DIR}/resources/bin/botflow-cli"

  if [[ "${HEADLESS_ONLY}" -eq 1 ]]; then
    local t_pack_start=${SECONDS}
    assemble_headless_package "${core_bin}" "${cli_bin}"
    T_PACK=$((SECONDS - t_pack_start))
    echo "[linux-pkg][TIMING] fast=${FAST_PACK} clean=${CLEAN_BUILD} total=${SECONDS}s core=${T_CORE}s ui=${T_UI}s pack=${T_PACK}s verify=${T_VERIFY}s"
    exit 0
  fi

  check_ldd_whitelist "${core_bin}"
  check_ldd_whitelist "${cli_bin}"
  check_ldd_whitelist "${STAGING_DIR}/resources/bin/afar-host" "afar_allowed_shared_libs"
  if [[ -f "${STAGING_DIR}/resources/bin/afar-viewer" ]]; then
    check_ldd_whitelist "${STAGING_DIR}/resources/bin/afar-viewer" "afar_viewer_allowed_shared_libs" "afar_viewer_banned_shared_libs"
  fi

  write_apprun_and_desktop "${STAGING_DIR}"
  generate_manifest_from_spec "${SPEC_PATH}" "${STAGING_DIR}" "${VERSION}"

  if [[ "${STAGE_ONLY}" -eq 1 ]]; then
    log "Running BF-261 Stage 1 + Stage 2 verification on AppDir staging..."
    python3 "${REPO_ROOT}/tools/check_arch.py" \
      --check-packaging linux \
      --staging-dir "${STAGING_DIR}" \
      --artifact "${STAGING_DIR}"
    log "Linux --stage-only verification PASSED."
    exit 0
  fi

  local t_pack_start=${SECONDS}
  if [[ "${APPIMAGE_ONLY}" -eq 0 ]]; then
    assemble_headless_package "${core_bin}" "${cli_bin}"
  fi

  local appimage_out="${OUT_DIR}/BotFlow-${PACKAGE_LABEL}-x86_64.AppImage"
  local stage2_target="${STAGING_DIR}"
  EXTRACT_TMP=""

  if command -v appimagetool >/dev/null 2>&1; then
    local appimage_comp_args=()
    if [[ "${FAST_PACK}" -eq 1 ]]; then
      local ait_help=""
      ait_help="$(appimagetool --help 2>&1 || true)"
      if echo "${ait_help}" | grep -q -- "--comp"; then
        if echo "${ait_help}" | grep -qi "zstd" && command -v mksquashfs >/dev/null 2>&1 && mksquashfs -help 2>&1 | grep -qi "zstd"; then
          appimage_comp_args=(--comp zstd)
        else
          appimage_comp_args=(--comp gzip)
        fi
        log "Fast AppImage compression active: ${appimage_comp_args[*]}"
      fi
    fi
    log "Packaging AppImage via appimagetool..."
    ARCH=x86_64 appimagetool ${appimage_comp_args[@]+"${appimage_comp_args[@]}"} "${STAGING_DIR}" "${appimage_out}"
    chmod +x "${appimage_out}"

    EXTRACT_TMP="$(mktemp -d)"
    trap '[[ -n "${EXTRACT_TMP:-}" ]] && rm -rf "${EXTRACT_TMP}"' EXIT
    log "Extracting AppImage for BF-261 Stage 2 verification..."
    (cd "${EXTRACT_TMP}" && "${appimage_out}" --appimage-extract >/dev/null)
    stage2_target="${EXTRACT_TMP}/squashfs-root"
  else
    log "WARN: appimagetool not found; packaging Stage 2 verification tarball alongside AppDir"
    local stage2_tar="${OUT_DIR}/BotFlow-${PACKAGE_LABEL}-x86_64-appdir.tar.gz"
    if [[ "${FAST_PACK}" -eq 1 ]]; then
      GZIP=-1 COPYFILE_DISABLE=1 tar -C "${STAGING_DIR}" -czf "${stage2_tar}" .
    else
      COPYFILE_DISABLE=1 tar -C "${STAGING_DIR}" -czf "${stage2_tar}" .
    fi
    stage2_target="${stage2_tar}"
  fi
  T_PACK=$((SECONDS - t_pack_start))

  local t_verify_start=${SECONDS}
  log "Running BF-261 dual-stage verification via tools/check_arch.py..."
  python3 "${REPO_ROOT}/tools/check_arch.py" \
    --check-packaging linux \
    --staging-dir "${STAGING_DIR}" \
    --artifact "${stage2_target}"

  if [[ -f "${REPO_ROOT}/tools/gate_fast_4piece.py" ]]; then
    python3 "${REPO_ROOT}/tools/gate_fast_4piece.py" \
      --repo "${REPO_ROOT}" --mode post-stage \
      --artifact-dir "${STAGING_DIR}" --expected-sha "${GIT_HEAD_SHA}" --os linux
  fi
  T_VERIFY=$((SECONDS - t_verify_start))

  rm -rf "${OUT_DIR}/_electron_cache_dist"

  if [[ -n "${INSTALL_DIR}" ]]; then
    install_desktop_bundle "${STAGING_DIR}" "${INSTALL_DIR}"
  fi

  echo "[linux-pkg][TIMING] fast=${FAST_PACK} clean=${CLEAN_BUILD} total=${SECONDS}s core=${T_CORE}s ui=${T_UI}s pack=${T_PACK}s verify=${T_VERIFY}s"
  log "Linux packaging PASSED."
}

main "$@"
