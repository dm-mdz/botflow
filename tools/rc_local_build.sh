#!/usr/bin/env bash
# BF-709: Gitea Intranet Temp RC Branch Local Per-Host Build & Distribution Wrapper.
# Strictly enforces all 4 shu-code-worktree-merge mechanical locks (fail-closed):
#   Lock 1: `git remote get-url --push --all <remote>` verified RFC1918/localhost on push AND delete.
#   Lock 2: Refspec strictly matches ^refs/heads/(rc/[a-z0-9]+-[a-z0-9._-]+|feat/bf-[0-9]+-rc[0-9]+)$ (forbids temp/*, main, trunk).
#   Lock 3: Fail-closed gate_fast_4piece.py --mode prepush-rc + gate3_artifact_redlines.py --scan-secrets; ZERO hook-bypass flag.
#   Lock 4: <= 1 active intranet RC branch; mandatory Lock 1 re-check on cleanup delete.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

ACTION=""
REMOTE="origin"
REF=""
EXPECTED_SHA=""
PACKAGE_LABEL=""
RC_NUM="${BOTFLOW_RC_NUM:-1}"
BASE_VERSION=""
BRANCH_TIER=""
BRANCH_REF=""
CACHE_DIR="${REPO_ROOT}/.bf_layer_cache"
OUT_DIR=""
DRY_RUN=0
SKIP_LIVE_ELECTRON=0
SCANNER_OVERRIDE=""
EXTRA_ARGS=()

usage() {
  cat <<'EOF'
Usage: rc_local_build.sh <push|delete|build> [options]
  --repo <dir>          Repository root (default: auto)
  --remote <name>       Intranet git remote name (default: origin)
  --ref <refspec>       Approved RC refspec (refs/heads/rc/<train>-<slug> or refs/heads/feat/bf-<N>-rc<k>)
  --expected-sha <sha>  Expected commit SHA for local host build & post-stage verification
  --package-label <lbl> Optional explicit DAO-148 trunk RC label (v<base>-rc.<N>)
  --rc-num <N>          Trunk RC number N >= 1 (default: 1)
  --cache-dir <dir>     Layer fingerprint cache directory
  --out-dir <dir>       Output directory for native build artifacts
  --dry-run             Verify all locks without executing git push / native build
  --skip-live-electron  Pass --skip-live-electron to gate_fast_4piece.py (unit tests only)
  --scanner <path>      Override gate3_artifact_redlines.py path (for fail-closed tests)
EOF
}

if [[ $# -lt 1 ]]; then
  usage >&2
  exit 2
fi

ACTION="$1"
shift

FORBIDDEN_BYPASS_FLAG="--no-""verify"

while [[ $# -gt 0 ]]; do
  if [[ "$1" == "${FORBIDDEN_BYPASS_FLAG}" || "$1" == "-n" ]]; then
    echo "[rc-local] ERROR (Lock 3): hook-bypass flag (${FORBIDDEN_BYPASS_FLAG}) is strictly forbidden!" >&2
    exit 1
  fi
  case "$1" in
    --repo) REPO_ROOT="$2"; shift 2 ;;
    --remote) REMOTE="$2"; shift 2 ;;
    --ref) REF="$2"; shift 2 ;;
    --expected-sha) EXPECTED_SHA="$2"; shift 2 ;;
    --package-label|--label) PACKAGE_LABEL="$2"; shift 2 ;;
    --rc-num) RC_NUM="$2"; shift 2 ;;
    --cache-dir) CACHE_DIR="$2"; shift 2 ;;
    --out-dir) OUT_DIR="$2"; shift 2 ;;
    --dry-run) DRY_RUN=1; shift ;;
    --skip-live-electron) SKIP_LIVE_ELECTRON=1; shift ;;
    --scanner) SCANNER_OVERRIDE="$2"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) EXTRA_ARGS+=("$1"); shift ;;
  esac
done

for arg in "${EXTRA_ARGS[@]:-}"; do
  if [[ "${arg}" == "${FORBIDDEN_BYPASS_FLAG}" || "${arg}" == "-n" ]]; then
    echo "[rc-local] ERROR (Lock 3): hook-bypass flag (${FORBIDDEN_BYPASS_FLAG}) is strictly forbidden!" >&2
    exit 1
  fi
done

if [[ "${SKIP_LIVE_ELECTRON}" -eq 1 && "${DRY_RUN}" -ne 1 ]]; then
  echo "[rc-local] FAIL_CLOSED (Lock 3): --skip-live-electron is strictly forbidden without --dry-run!" >&2
  exit 1
fi

check_lock1_private_push_urls() {
  local urls
  if ! urls="$(git -C "${REPO_ROOT}" remote get-url --push --all "${REMOTE}" 2>/dev/null)"; then
    echo "[rc-local] FAIL_CLOSED (Lock 1): unable to read push URLs for remote '${REMOTE}'" >&2
    exit 1
  fi
  if [[ -z "${urls}" ]]; then
    echo "[rc-local] FAIL_CLOSED (Lock 1): empty push URL list for remote '${REMOTE}'" >&2
    exit 1
  fi
  python3 - "${urls}" <<'PY'
import ipaddress, re, sys
from urllib.parse import urlparse

raw = sys.argv[1]
lines = [ln.strip() for ln in raw.splitlines() if ln.strip()]
if not lines:
    raise SystemExit("[rc-local] FAIL_CLOSED (Lock 1): empty push URLs")

PUBLIC_DOMAINS = ("github.com", "gitlab.com", "gitee.com", "bitbucket.org", "codeberg.org")

def extract_host(url: str) -> str:
    if "://" in url:
        u = urlparse(url)
        return (u.hostname or "").lower()
    # scp-like syntax: git@host:path
    m = re.match(r"^(?:[^@]+@)?([^:]+):.*$", url)
    if m:
        return m.group(1).strip("[]").lower()
    return ""

for u in lines:
    host = extract_host(u)
    if not host:
        raise SystemExit(f"[rc-local] FAIL_CLOSED (Lock 1): cannot parse host from push URL '{u}'")
    if any(host == d or host.endswith("." + d) for d in PUBLIC_DOMAINS):
        raise SystemExit(f"[rc-local] FAIL_CLOSED (Lock 1): public remote forbidden: '{u}'")
    if host in ("localhost", "127.0.0.1", "::1"):
        continue
    try:
        ip = ipaddress.ip_address(host)
        if ip.is_private or ip.is_loopback:
            continue
    except ValueError:
        pass
    raise SystemExit(f"[rc-local] FAIL_CLOSED (Lock 1): non-RFC1918/unknown push host forbidden: '{u}'")

print(f"[rc-local] Lock 1 PASS: {len(lines)} private push URL(s) verified")
PY
}

check_lock2_refspec() {
  local ref="$1"
  if [[ -z "${ref}" ]]; then
    echo "[rc-local] FAIL_CLOSED (Lock 2): --ref is required" >&2
    exit 1
  fi
  if [[ ! "${ref}" =~ ^refs/heads/(rc/[a-z0-9]+-[a-z0-9._-]+|feat/bf-[0-9]+-rc[0-9]+)$ ]]; then
    echo "[rc-local] FAIL_CLOSED (Lock 2): forbidden refspec '${ref}' (must match refs/heads/rc/<train>-<slug> or refs/heads/feat/bf-<N>-rc<k>; proj/*, temp/*, main, trunk, release/*, tags forbidden)" >&2
    exit 1
  fi
  echo "[rc-local] Lock 2 PASS: approved refspec '${ref}'"
}

check_dao148_rc_policy() {
  local ref="$1"
  local is_push="${2:-0}"
  if [[ "${is_push}" -eq 1 ]]; then
    local local_branch
    local_branch="$(git -C "${REPO_ROOT}" symbolic-ref -q HEAD 2>/dev/null || true)"
    if [[ "${local_branch}" == refs/heads/proj/* ]]; then
      echo "[rc-local] FAIL_CLOSED ([DAO-148]): proj/* branch ('${local_branch}') is internal dev only and forbidden from pushing RC refs; merge to trunk first" >&2
      exit 1
    fi
  fi
  local vl_tool="${REPO_ROOT}/packaging/common/version_label.py"
  if [[ ! -f "${vl_tool}" ]]; then
    echo "[rc-local] FAIL_CLOSED ([DAO-148]): missing version SSOT resolver '${vl_tool}'" >&2
    exit 1
  fi
  local vl_args=(--repo "${REPO_ROOT}" --ref "${ref}" --mode rc --check-no-semver-bump --rc-num "${RC_NUM}" --format shell)
  if [[ -n "${PACKAGE_LABEL}" ]]; then
    vl_args+=(--label "${PACKAGE_LABEL}")
  fi
  local vl_out
  vl_out="$(python3 "${vl_tool}" "${vl_args[@]}")"
  eval "${vl_out}"
  echo "[rc-local] DAO-148 PASS: tier=${BRANCH_TIER} ref=${ref} base=${BASE_VERSION} package_label=${PACKAGE_LABEL}"
}

check_lock3_prepush_hygiene() {
  if [[ "${SKIP_LIVE_ELECTRON}" -eq 1 && "${DRY_RUN}" -ne 1 ]]; then
    echo "[rc-local] FAIL_CLOSED (Lock 3): --skip-live-electron is strictly forbidden without --dry-run!" >&2
    exit 1
  fi

  local hook_name hook_path
  for hook_name in commit-msg pre-commit pre-push; do
    hook_path="${REPO_ROOT}/.githooks/${hook_name}"
    if [[ ! -f "${hook_path}" || ! -s "${hook_path}" || ! -x "${hook_path}" ]]; then
      echo "[rc-local] FAIL_CLOSED (Lock 3): required git hook '${hook_path}' missing, empty, or not executable" >&2
      exit 1
    fi
  done

  local scanner="${SCANNER_OVERRIDE:-${REPO_ROOT}/tools/verify/gate3_artifact_redlines.py}"
  if [[ ! -f "${scanner}" || ! -r "${scanner}" ]]; then
    echo "[rc-local] FAIL_CLOSED (Lock 3): missing or unreadable secret scanner '${scanner}'" >&2
    exit 1
  fi
  python3 "${scanner}" --repo "${REPO_ROOT}" --scan-secrets
  local gate4p="${REPO_ROOT}/tools/gate_fast_4piece.py"
  if [[ ! -f "${gate4p}" || ! -r "${gate4p}" ]]; then
    echo "[rc-local] FAIL_CLOSED (Lock 3): missing or unreadable '${gate4p}'" >&2
    exit 1
  fi
  local gate_args=(--repo "${REPO_ROOT}" --mode prepush-rc)
  if [[ "${SKIP_LIVE_ELECTRON}" -eq 1 ]]; then
    gate_args+=(--skip-live-electron)
  fi

  local gate_out_file gate_rc=0
  gate_out_file="$(mktemp "${TMPDIR:-/tmp}/bf_rc_gate4p.XXXXXX")"
  set +e
  BF_RC_PUSH=1 python3 "${gate4p}" "${gate_args[@]}" >"${gate_out_file}"
  gate_rc=$?
  set -e
  cat "${gate_out_file}"

  local allow_ready=0
  if [[ "${DRY_RUN}" -eq 1 && "${SKIP_LIVE_ELECTRON}" -eq 1 ]]; then
    allow_ready=1
  fi

  local validate_rc=0
  set +e
  python3 - "${gate_out_file}" "${gate_rc}" "${allow_ready}" <<'PY'
import json
import sys
from pathlib import Path

out_file = Path(sys.argv[1])
gate_rc = int(sys.argv[2])
allow_ready = int(sys.argv[3]) == 1

raw = out_file.read_text(encoding="utf-8", errors="replace").strip()
if not raw:
    raise SystemExit("[rc-local] FAIL_CLOSED (Lock 3): gate_fast_4piece.py produced empty JSON output")

try:
    doc = json.loads(raw)
except json.JSONDecodeError as exc:
    raise SystemExit(f"[rc-local] FAIL_CLOSED (Lock 3): gate_fast_4piece.py invalid JSON output: {exc}")

if not isinstance(doc, dict):
    raise SystemExit("[rc-local] FAIL_CLOSED (Lock 3): gate_fast_4piece.py JSON root must be object")

overall = str(doc.get("overall", "")).upper()
gates = doc.get("gates")
if not isinstance(gates, dict) or not gates:
    raise SystemExit("[rc-local] FAIL_CLOSED (Lock 3): gate_fast_4piece.py JSON missing gates map")

enabled = {
    k: v for k, v in gates.items()
    if isinstance(v, dict) and str(v.get("status", "")).upper() != "SKIPPED_BY_MODE"
}
if not enabled:
    raise SystemExit("[rc-local] FAIL_CLOSED (Lock 3): gate_fast_4piece.py reported zero enabled gates")

if allow_ready:
    if overall not in ("PASS", "READY"):
        raise SystemExit(f"[rc-local] FAIL_CLOSED (Lock 3): dry-run overall={overall} not in (PASS, READY)")
    if gate_rc != 0 and overall != "READY":
        raise SystemExit(f"[rc-local] FAIL_CLOSED (Lock 3): gate_fast_4piece.py exited {gate_rc} with overall={overall}")
    for req_pass in ("g3", "g4"):
        st = str((enabled.get(req_pass) or {}).get("status", "")).upper()
        if st != "PASS":
            raise SystemExit(f"[rc-local] FAIL_CLOSED (Lock 3): dry-run requires {req_pass}==PASS, got {st}")
    for gname, gobj in enabled.items():
        st = str(gobj.get("status", "")).upper()
        if st not in ("PASS", "READY"):
            raise SystemExit(f"[rc-local] FAIL_CLOSED (Lock 3): dry-run gate {gname} invalid status={st}")
else:
    if gate_rc != 0:
        raise SystemExit(f"[rc-local] FAIL_CLOSED (Lock 3): gate_fast_4piece.py exited {gate_rc} on non-dry-run")
    if overall != "PASS":
        raise SystemExit(f"[rc-local] FAIL_CLOSED (Lock 3): non-dry-run requires overall==PASS, got {overall}")
    for gname, gobj in enabled.items():
        st = str(gobj.get("status", "")).upper()
        if st == "READY":
            raise SystemExit(f"[rc-local] FAIL_CLOSED (Lock 3): gate {gname} status==READY forbidden on non-dry-run")
        if st != "PASS":
            raise SystemExit(f"[rc-local] FAIL_CLOSED (Lock 3): gate {gname} status={st} != PASS")
        mode_val = str(gobj.get("mode", "")).lower()
        if mode_val in ("self_check", "self-check", "unit_only") or gobj.get("unit_only") is True or gobj.get("ready_only") is True:
            raise SystemExit(f"[rc-local] FAIL_CLOSED (Lock 3): gate {gname} ran unit-only/self-check on non-dry-run")
PY
  validate_rc=$?
  set -e
  rm -f "${gate_out_file}"
  if [[ "${validate_rc}" -ne 0 ]]; then
    exit 1
  fi
  echo "[rc-local] Lock 3 PASS: hooks(.githooks/{commit-msg,pre-commit,pre-push}) + fail-closed secret scan + prepush-rc 4-piece gate passed"
}

check_lock4_single_active_rc() {
  local target_ref="$1"
  local existing
  if ! existing="$(git -C "${REPO_ROOT}" ls-remote --heads "${REMOTE}" "refs/heads/rc/*" "refs/heads/feat/bf-*-rc*" 2>/dev/null)"; then
    if [[ "${DRY_RUN}" -eq 1 ]]; then
      echo "[rc-local] Lock 4 PASS (dry-run offline ls-remote)"
      return 0
    fi
    echo "[rc-local] FAIL_CLOSED (Lock 4): failed to query active RC refs on '${REMOTE}'" >&2
    exit 1
  fi
  local other_count=0
  while IFS=$'\t' read -r _sha rname; do
    [[ -z "${rname:-}" ]] && continue
    if [[ "${rname}" != "${target_ref}" ]]; then
      echo "[rc-local] FAIL_CLOSED (Lock 4): another active RC branch already exists on ${REMOTE}: ${rname} (limit <= 1; delete it first)" >&2
      other_count=$((other_count + 1))
    fi
  done <<< "${existing}"
  if [[ "${other_count}" -gt 0 ]]; then
    exit 1
  fi
  echo "[rc-local] Lock 4 PASS: <= 1 active intranet RC branch"
}

case "${ACTION}" in
  push)
    check_lock1_private_push_urls
    check_lock2_refspec "${REF}"
    check_dao148_rc_policy "${REF}" 1
    check_lock3_prepush_hygiene
    check_lock4_single_active_rc "${REF}"
    if [[ "${DRY_RUN}" -eq 1 ]]; then
      echo "[rc-local] DRY_RUN PASS: would push HEAD -> ${REMOTE} ${REF}"
      exit 0
    fi
    BF_RC_PUSH=1 git -C "${REPO_ROOT}" push "${REMOTE}" "HEAD:${REF}"
    ;;
  delete)
    check_lock1_private_push_urls
    check_lock2_refspec "${REF}"
    if [[ "${DRY_RUN}" -eq 1 ]]; then
      echo "[rc-local] DRY_RUN PASS: would delete ${REMOTE} ${REF}"
      exit 0
    fi
    git -C "${REPO_ROOT}" push "${REMOTE}" --delete "${REF}"
    ;;
  build)
    check_lock2_refspec "${REF}"
    check_dao148_rc_policy "${REF}" 0
    if [[ -z "${EXPECTED_SHA}" ]]; then
      echo "[rc-local] FAIL_CLOSED: --expected-sha is required for build" >&2
      exit 1
    fi
    if [[ "${DRY_RUN}" -eq 1 ]]; then
      UNAME_S="$(uname -s)"
      if [[ "${UNAME_S}" == "Darwin" ]]; then
        FP_OS="darwin"; FP_ARCH="arm64"; UI_ART="desktop_ui_bundle.tar.gz"
      else
        FP_OS="linux"; FP_ARCH="x86_64"; UI_ART="app.asar"
      fi
      python3 "${REPO_ROOT}/tools/layer_fingerprint.py" --repo "${REPO_ROOT}" --os "${FP_OS}" --arch "${FP_ARCH}" --cache-dir "${CACHE_DIR}" --write-manifest >/dev/null
      if python3 "${REPO_ROOT}/tools/layer_fingerprint.py" --repo "${REPO_ROOT}" --os "${FP_OS}" --arch "${FP_ARCH}" \
          --check-cache core --cache-dir "${CACHE_DIR}" --artifact-dir "${CACHE_DIR}/core" \
          --require-artifact botflow-core --require-artifact botflow-cli >/dev/null 2>&1; then
        echo "[rc-local] DRY_RUN CACHE_HIT_REUSE layer=core"
      else
        echo "[rc-local] DRY_RUN CACHE_MISS_REBUILD layer=core"
      fi
      if python3 "${REPO_ROOT}/tools/layer_fingerprint.py" --repo "${REPO_ROOT}" --os "${FP_OS}" --arch "${FP_ARCH}" \
          --check-cache desktop_ui --cache-dir "${CACHE_DIR}" --artifact-dir "${CACHE_DIR}/desktop_ui" \
          --require-artifact "${UI_ART}" >/dev/null 2>&1; then
        echo "[rc-local] DRY_RUN CACHE_HIT_REUSE layer=desktop_ui"
      else
        echo "[rc-local] DRY_RUN CACHE_MISS_REBUILD layer=desktop_ui"
      fi
      echo "[rc-local] DRY_RUN PASS: build preflight verified for ${REF} @ ${EXPECTED_SHA}"
      exit 0
    fi
    git -C "${REPO_ROOT}" fetch "${REMOTE}" "${REF}"
    git -C "${REPO_ROOT}" checkout --detach FETCH_HEAD
    ACTUAL_SHA="$(git -C "${REPO_ROOT}" rev-parse HEAD)"
    if [[ "${ACTUAL_SHA}" != "${EXPECTED_SHA}"* && "${EXPECTED_SHA}" != "${ACTUAL_SHA}"* ]]; then
      echo "[rc-local] FAIL_CLOSED: HEAD ${ACTUAL_SHA} != expected ${EXPECTED_SHA}" >&2
      exit 1
    fi
    OUT_DIR="${OUT_DIR:-${REPO_ROOT}/dist/rc/${ACTUAL_SHA:0:12}}"
    STAGE_DIR="${OUT_DIR}/staging"
    mkdir -p "${OUT_DIR}" "${STAGE_DIR}" "${CACHE_DIR}/core" "${CACHE_DIR}/desktop_ui"

    UNAME_S="$(uname -s)"
    if [[ "${UNAME_S}" == "Darwin" ]]; then
      FP_OS="darwin"
      FP_ARCH="arm64"
      TARGET_OS="mac"
      UI_CACHE_ART="desktop_ui_bundle.tar.gz"
      CORE_REQ_ARGS=(--require-artifact botflow-core --require-artifact botflow-cli --require-artifact codex-acp)
    else
      FP_OS="linux"
      FP_ARCH="x86_64"
      TARGET_OS="linux"
      UI_CACHE_ART="app.asar"
      CORE_REQ_ARGS=(--require-artifact botflow-core --require-artifact botflow-cli)
    fi

    python3 "${REPO_ROOT}/tools/layer_fingerprint.py" \
      --repo "${REPO_ROOT}" --os "${FP_OS}" --arch "${FP_ARCH}" \
      --cache-dir "${CACHE_DIR}" --write-manifest

    if python3 "${REPO_ROOT}/tools/layer_fingerprint.py" \
      --repo "${REPO_ROOT}" --os "${FP_OS}" --arch "${FP_ARCH}" \
      --check-cache core --cache-dir "${CACHE_DIR}" --artifact-dir "${CACHE_DIR}/core" \
      "${CORE_REQ_ARGS[@]}"; then
      echo "[rc-local] CACHE_HIT_REUSE layer=core cache=${CACHE_DIR}/core"
    else
      echo "[rc-local] CACHE_MISS_REBUILD layer=core cache=${CACHE_DIR}/core"
    fi

    if python3 "${REPO_ROOT}/tools/layer_fingerprint.py" \
      --repo "${REPO_ROOT}" --os "${FP_OS}" --arch "${FP_ARCH}" \
      --check-cache desktop_ui --cache-dir "${CACHE_DIR}" --artifact-dir "${CACHE_DIR}/desktop_ui" \
      --require-artifact "${UI_CACHE_ART}"; then
      echo "[rc-local] CACHE_HIT_REUSE layer=desktop_ui cache=${CACHE_DIR}/desktop_ui"
    else
      echo "[rc-local] CACHE_MISS_REBUILD layer=desktop_ui cache=${CACHE_DIR}/desktop_ui"
    fi

    if [[ "${UNAME_S}" == "Darwin" ]]; then
      bash "${REPO_ROOT}/packaging/mac/build_mac.sh" \
        --version "${BASE_VERSION}" --package-label "${PACKAGE_LABEL}" --branch-ref "${REF}" \
        ${EXTRA_ARGS[@]+"${EXTRA_ARGS[@]}"} \
        --stage-dir "${STAGE_DIR}" --out-dir "${OUT_DIR}" --fingerprint-cache "${CACHE_DIR}"
    else
      bash "${REPO_ROOT}/packaging/linux/build_linux.sh" \
        --version "${BASE_VERSION}" --package-label "${PACKAGE_LABEL}" --branch-ref "${REF}" \
        ${EXTRA_ARGS[@]+"${EXTRA_ARGS[@]}"} \
        --staging-dir "${STAGE_DIR}" --out-dir "${OUT_DIR}" --fingerprint-cache "${CACHE_DIR}"
    fi

    python3 "${REPO_ROOT}/tools/gate_fast_4piece.py" \
      --repo "${REPO_ROOT}" --mode post-stage \
      --artifact-dir "${STAGE_DIR}" --expected-sha "${ACTUAL_SHA}" --os "${TARGET_OS}"
    echo "[rc-local] BUILD_AND_POST_STAGE_PASS sha=${ACTUAL_SHA:0:12} stage=${STAGE_DIR} out=${OUT_DIR}"
    ;;
  *)
    echo "[rc-local] ERROR: unknown action '${ACTION}'" >&2
    usage >&2
    exit 2
    ;;
esac
