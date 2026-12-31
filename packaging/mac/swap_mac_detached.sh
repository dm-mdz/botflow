#!/usr/bin/env bash
# BotFlow macOS launchd-detached atomic app swapper (BF-1135 Slice 2).
# Solves self-swap process-tree suicide when invoked from inside live BotFlow.app -> botflow-core:
#   1. Validates staged BotFlow.app fail-closed (codesign --verify --deep --strict + exact BF-1121 Identifiers)
#      BEFORE quitting the live app.
#   2. Bootstraps a transient user LaunchAgent (`launchctl bootstrap gui/$(id -u)`) with
#      AbandonProcessGroup=true, KeepAlive=false, RunAtLoad=true so the swap worker survives
#      BotFlow.app / botflow-core process-group teardown (even parent SIGKILL).
#   3. Gracefully quits live app, performs atomic backup + ditto swap with automatic rollback on failure,
#      verifies post-swap health (running app + botflow-core + release-manifest git_sha + RPC LISTEN),
#      writes a structured receipt, removes the transient plist, and asynchronously boots out its label.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
SCRIPT_REAL="$(python3 -c 'import os,sys; print(os.path.realpath(sys.argv[1]))' "${BASH_SOURCE[0]}")"
UID_NUM="$(id -u)"

MODE="dispatch"
STAGED=""
TARGET="/Applications/BotFlow.app"
BACKUP=""
DATA_DIR="${HOME}/Library/Application Support/botflow-desktop/data"
LOG_PATH=""
WORK_TMP=""
RPC_PORT="41689"
HEALTH_TIMEOUT="30"
DELAY_SEC="0"
DRY_RUN=0
SKIP_PORT_CHECK=0
SKIP_LAUNCH=0
ALLOW_UNSIGNED_TEST=0
FORCE_VERIFY_FAIL_TEST=0
FORCE_POST_CODESIGN_TEST=0
WORKER_LABEL=""
WORKER_PLIST=""
WORKER_PLIST_DIR=""
WORKER_LAUNCHD_LOG=""
WORKER_FINAL_WRITTEN=0
_DEF_TMP="${TMPDIR:-/tmp}"
SELF_TEST_DIR="${_DEF_TMP%/}/bf1135_swap_selftest"

usage() {
  cat <<'EOF'
Usage:
  swap_mac_detached.sh --staged <path/to/BotFlow.app> [options]
  swap_mac_detached.sh --self-test [--work-dir <dir>]

Options:
  --staged <path>           Staged BotFlow.app bundle to install (required in swap mode)
  --target <path>           Target app path (default: /Applications/BotFlow.app)
  --backup <path>           Backup path for prior target (default: alongside --staged)
  --data-dir <path>         User data dir to preserve & assert intact
  --log <path>              Worker stdout/stderr log file (default: alongside --staged)
  --work-tmp <dir>          Transient plist directory (default: parent of --log)
  --rpc-port <port>         botflow-core TCP port to assert LISTEN (default: 41689)
  --health-timeout <sec>    Post-swap health gate timeout seconds (default: 30)
  --skip-port-check         Skip TCP LISTEN check in post-swap health gate
  --dry-run                 Validate inputs & render plist preview without invoking launchctl
  --self-test               Run isolated DAO-183 launchd parent-SIGKILL + rollback self-test
  --work-dir <dir>          Scratch directory for --self-test (ExternalSSD default)
  -h, --help                Show this help
EOF
}

die() {
  echo "[swap_mac_detached] ERROR: $*" >&2
  exit 1
}

log_msg() {
  echo "[swap_mac_detached] $(date '+%Y-%m-%d %H:%M:%S') $*"
}

abs_norm_path() {
  python3 - "$1" <<'PY'
import os, re, sys
p = sys.argv[1]
if not p or re.search(r'[\x00-\x1f\x7f]', p):
    raise SystemExit("path contains empty or forbidden control/newline characters")
print(os.path.abspath(os.path.expanduser(p)))
PY
}

real_norm_path() {
  python3 - "$1" <<'PY'
import os, re, sys
p = sys.argv[1]
if not p or re.search(r'[\x00-\x1f\x7f]', p):
    raise SystemExit("path contains empty or forbidden control/newline characters")
print(os.path.realpath(os.path.expanduser(p)))
PY
}

read_manifest_sha() {
  local app_dir="$1"
  local manifest="${app_dir}/Contents/Resources/release-manifest.json"
  if [[ ! -f "${manifest}" ]]; then
    echo ""
    return 0
  fi
  python3 - "${manifest}" <<'PY'
import json, sys
try:
    d = json.load(open(sys.argv[1], encoding="utf-8"))
    print(str(d.get("git_sha", "")).strip())
except Exception:
    print("")
PY
}

check_writable_parent() {
  local path="$1"
  local label="$2"
  local parent
  parent="$(dirname "${path}")"
  if [[ "${parent}" == "/" || "${parent}" == "${HOME}/Desktop" || "${parent}" == "${HOME}/Desktop/"* ]]; then
    die "Refusing to write ${label} directly under root '/' or Desktop: ${path}"
  fi
  mkdir -p "${parent}" 2>/dev/null || die "Cannot create parent dir for ${label}: ${parent}"
  [[ -w "${parent}" ]] || die "Parent dir for ${label} is not writable: ${parent}"
}

verify_app_signature_and_ids() {
  local app_dir="$1"
  local force_check="${2:-0}"
  if [[ "${ALLOW_UNSIGNED_TEST}" -eq 1 && "${force_check}" -eq 0 ]]; then
    return 0
  fi
  if ! codesign --verify --deep --strict "${app_dir}" >/dev/null 2>&1; then
    echo "[swap_mac_detached] ERROR: codesign --verify --deep --strict FAILED on ${app_dir}" >&2
    return 1
  fi

  local info
  info="$(codesign -dvv "${app_dir}" 2>&1 || true)"
  if ! printf '%s\n' "${info}" | grep -Fx "Identifier=com.botflow.desktop" >/dev/null; then
    echo "[swap_mac_detached] ERROR: Bundle Identifier mismatch on ${app_dir}: expected exact Identifier=com.botflow.desktop" >&2
    return 1
  fi

  if [[ -f "${app_dir}/Contents/Helpers/afar-host" ]]; then
    local host_info
    host_info="$(codesign -dvv "${app_dir}/Contents/Helpers/afar-host" 2>&1 || true)"
    if ! printf '%s\n' "${host_info}" | grep -Fx "Identifier=com.botflow.desktop.afar-host" >/dev/null; then
      echo "[swap_mac_detached] ERROR: Helper Identifier mismatch on afar-host: expected exact Identifier=com.botflow.desktop.afar-host" >&2
      return 1
    fi
  fi
  if [[ -f "${app_dir}/Contents/Helpers/afar-viewer" ]]; then
    local viewer_info
    viewer_info="$(codesign -dvv "${app_dir}/Contents/Helpers/afar-viewer" 2>&1 || true)"
    if ! printf '%s\n' "${viewer_info}" | grep -Fx "Identifier=com.botflow.desktop.afar-viewer" >/dev/null; then
      echo "[swap_mac_detached] ERROR: Helper Identifier mismatch on afar-viewer: expected exact Identifier=com.botflow.desktop.afar-viewer" >&2
      return 1
    fi
  fi
  return 0
}

list_target_pids() {
  local tgt="$1"
  local self_pid="$$"
  local parent_pid="${PPID:-0}"
  python3 - "${tgt}" "${self_pid}" "${parent_pid}" <<'PY'
import subprocess, sys
tgt = sys.argv[1].rstrip("/") + "/"
self_pid = sys.argv[2]
parent_pid = sys.argv[3]
res = subprocess.run(["ps", "-axo", "pid=,command="], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, errors="replace")
pids = []
for raw in res.stdout.splitlines():
    line = raw.strip()
    if not line:
        continue
    parts = line.split(None, 1)
    if len(parts) < 2:
        continue
    pid, cmd = parts[0], parts[1]
    if pid in (self_pid, parent_pid):
        continue
    if "swap_mac_detached.sh" in cmd:
        continue
    if tgt in cmd:
        pids.append(pid)
print(" ".join(pids))
PY
}

ps_has_cmd() {
  local needle="$1"
  python3 - "${needle}" <<'PY'
import subprocess, sys
needle = sys.argv[1]
res = subprocess.run(["ps", "-axo", "command="], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, errors="replace")
for line in res.stdout.splitlines():
    if "swap_mac_detached.sh" in line:
        continue
    if needle in line:
        raise SystemExit(0)
raise SystemExit(1)
PY
}

port_is_listening() {
  local port="$1"
  if command -v lsof >/dev/null 2>&1; then
    lsof -nP -iTCP:"${port}" -sTCP:LISTEN >/dev/null 2>&1 && return 0
  fi
  if command -v nc >/dev/null 2>&1; then
    nc -z 127.0.0.1 "${port}" >/dev/null 2>&1 && return 0
  fi
  return 1
}

write_launchd_plist() {
  local plist_out="$1"
  local label="$2"
  local log_file="$3"
  shift 3
  python3 - "${plist_out}" "${label}" "${log_file}" "$@" <<'PY'
import os, plistlib, re, sys

plist_out = sys.argv[1]
label = sys.argv[2]
log_file = sys.argv[3]
prog_args = list(sys.argv[4:])

for item in [plist_out, label, log_file, *prog_args]:
    if re.search(r"[\x00-\x1f\x7f]", item):
        raise SystemExit(f"Forbidden control/newline char in launchd arg: {item!r}")

payload = {
    "Label": label,
    "ProgramArguments": prog_args,
    "RunAtLoad": True,
    "KeepAlive": False,
    "AbandonProcessGroup": True,
    "StandardOutPath": log_file,
    "StandardErrorPath": log_file,
}
data = plistlib.dumps(payload, fmt=plistlib.FMT_XML, sort_keys=True)
flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL
if hasattr(os, "O_NOFOLLOW"):
    flags |= os.O_NOFOLLOW
fd = os.open(plist_out, flags, 0o600)
try:
    with os.fdopen(fd, "wb") as fp:
        fp.write(data)
except Exception:
    try:
        os.close(fd)
    except OSError:
        pass
    raise
PY
}

run_dispatch() {
  [[ -n "${STAGED}" ]] || die "Missing required --staged <path/to/BotFlow.app>"
  STAGED="$(abs_norm_path "${STAGED}")"
  TARGET="$(abs_norm_path "${TARGET}")"
  DATA_DIR="$(abs_norm_path "${DATA_DIR}")"

  [[ -d "${STAGED}" ]] || die "--staged is not an existing directory: ${STAGED}"
  local staged_real target_real
  staged_real="$(real_norm_path "${STAGED}")"
  target_real="$(real_norm_path "${TARGET}")"
  [[ "${staged_real}" != "${target_real}" ]] || die "--staged and --target must not point to the same path: ${staged_real}"

  verify_app_signature_and_ids "${STAGED}" || exit 1

  local expected_sha ts staged_parent sha_tag
  expected_sha="$(read_manifest_sha "${STAGED}")"
  ts="$(date '+%Y%m%d_%H%M%S')"
  staged_parent="$(dirname "${STAGED}")"
  sha_tag="${expected_sha:0:8}"
  [[ -n "${sha_tag}" ]] || sha_tag="${ts}"

  if [[ -z "${BACKUP}" ]]; then
    BACKUP="${staged_parent}/BotFlow.app.backup_pre_${sha_tag}"
  fi
  BACKUP="$(abs_norm_path "${BACKUP}")"

  if [[ -z "${LOG_PATH}" ]]; then
    LOG_PATH="${staged_parent}/swap_mac_detached_${ts}_$$.log"
  fi
  LOG_PATH="$(abs_norm_path "${LOG_PATH}")"

  if [[ -z "${WORK_TMP}" ]]; then
    WORK_TMP="$(dirname "${LOG_PATH}")"
  fi
  WORK_TMP="$(abs_norm_path "${WORK_TMP}")"

  check_writable_parent "${LOG_PATH}" "--log"
  check_writable_parent "${BACKUP}" "--backup"
  check_writable_parent "${WORK_TMP}/probe" "--work-tmp"
  mkdir -p "${WORK_TMP}"

  local label plist_dir owned_plist_dir plist_path launchd_log
  label="com.botflow.desktop.swap.${ts}.$$"
  # macOS launchd rejects plists & StandardOutPath on external /Volumes/* mounts (errno 5 I/O error).
  # Create an unpredictable 0700 private subdir in /tmp via mktemp -d (CWE-59/CWE-377 safe)
  # whenever WORK_TMP resides under /Volumes/, while the worker redirects all real logs to --log.
  plist_dir="${WORK_TMP}"
  owned_plist_dir=""
  if [[ "${plist_dir}" == /Volumes/* ]]; then
    plist_dir="$(mktemp -d /tmp/com.botflow.desktop.swap.XXXXXXXXXX)"
    chmod 700 "${plist_dir}"
    owned_plist_dir="${plist_dir}"
  fi
  plist_path="${plist_dir}/${label}.plist"
  launchd_log="${plist_dir}/${label}.launchd.log"

  local worker_args=(
    "/bin/bash" "${SCRIPT_REAL}" "--worker"
    "--label" "${label}"
    "--plist" "${plist_path}"
    "--plist-dir" "${owned_plist_dir}"
    "--launchd-log" "${launchd_log}"
    "--staged" "${STAGED}"
    "--target" "${TARGET}"
    "--backup" "${BACKUP}"
    "--data-dir" "${DATA_DIR}"
    "--log" "${LOG_PATH}"
    "--rpc-port" "${RPC_PORT}"
    "--health-timeout" "${HEALTH_TIMEOUT}"
    "--delay-sec" "${DELAY_SEC}"
  )
  [[ "${SKIP_PORT_CHECK}" -eq 1 ]] && worker_args+=("--skip-port-check")
  [[ "${SKIP_LAUNCH}" -eq 1 ]] && worker_args+=("--skip-launch")
  [[ "${ALLOW_UNSIGNED_TEST}" -eq 1 ]] && worker_args+=("--allow-unsigned-test")
  [[ "${FORCE_VERIFY_FAIL_TEST}" -eq 1 ]] && worker_args+=("--force-verify-fail-test")
  [[ "${FORCE_POST_CODESIGN_TEST}" -eq 1 ]] && worker_args+=("--force-post-codesign-test")

  write_launchd_plist "${plist_path}" "${label}" "${launchd_log}" "${worker_args[@]}" \
    || { [[ -n "${owned_plist_dir}" ]] && rm -rf "${owned_plist_dir}"; exit 1; }

  if [[ "${DRY_RUN}" -eq 1 ]]; then
    echo "DRY_RUN_OK label=${label} plist=${plist_path} staged=${STAGED} target=${TARGET} backup=${BACKUP} sha=${expected_sha:-none}"
    cat "${plist_path}"
    rm -f "${plist_path}"
    [[ -n "${owned_plist_dir}" ]] && rm -rf "${owned_plist_dir}"
    return 0
  fi

  launchctl bootout "gui/${UID_NUM}/${label}" >/dev/null 2>&1 || true
  launchctl bootstrap "gui/${UID_NUM}" "${plist_path}" \
    || { rm -f "${plist_path}" "${launchd_log}"; [[ -n "${owned_plist_dir}" ]] && rm -rf "${owned_plist_dir}"; die "launchctl bootstrap gui/${UID_NUM} failed for ${plist_path}"; }

  echo "DISPATCHED label=${label} plist=${plist_path} log=${LOG_PATH} sha=${expected_sha:-none}"
}

run_worker() {
  [[ -n "${WORKER_LABEL}" && -n "${WORKER_PLIST}" && -n "${STAGED}" && -n "${TARGET}" && -n "${BACKUP}" && -n "${LOG_PATH}" ]] \
    || die "--worker missing required parameters"

  mkdir -p "$(dirname "${LOG_PATH}")"
  exec >> "${LOG_PATH}" 2>&1

  WORKER_FINAL_WRITTEN=0
  local moved_target=0
  local data_existed_before=0
  [[ -d "${DATA_DIR}" ]] && data_existed_before=1
  local expected_sha
  expected_sha="$(read_manifest_sha "${STAGED}")"

  cleanup_temp_files() {
    rm -f "${WORKER_PLIST}" >/dev/null 2>&1 || true
    if [[ -n "${WORKER_LAUNCHD_LOG}" && "${WORKER_LAUNCHD_LOG}" != "${LOG_PATH}" ]]; then
      rm -f "${WORKER_LAUNCHD_LOG}" >/dev/null 2>&1 || true
    fi
    if [[ -n "${WORKER_PLIST_DIR}" && "${WORKER_PLIST_DIR}" == /tmp/com.botflow.desktop.swap.* ]]; then
      rm -rf "${WORKER_PLIST_DIR}" >/dev/null 2>&1 || true
    fi
  }

  schedule_self_cleanup() {
    cleanup_temp_files
    # Async bootout AFTER receipt is flushed & plist removed so launchd never SIGTERMs us mid-flush
    (sleep 1; launchctl bootout "gui/${UID_NUM}/${WORKER_LABEL}" >/dev/null 2>&1 || true) </dev/null >/dev/null 2>&1 &
  }

  emit_result() {
    local status="$1"
    shift
    cleanup_temp_files
    if [[ "${WORKER_FINAL_WRITTEN:-0}" -eq 0 ]]; then
      WORKER_FINAL_WRITTEN=1
      echo "[swap_mac_detached] RESULT=${status} $*"
      sync >/dev/null 2>&1 || true
    fi
    schedule_self_cleanup
  }

  on_unexpected_exit() {
    local rc=$?
    if [[ "${WORKER_FINAL_WRITTEN:-0}" -eq 0 ]]; then
      emit_result "FAIL" "reason=unexpected_exit_${rc} target=${TARGET} sha=${expected_sha:-none}"
    fi
  }
  trap on_unexpected_exit EXIT

  log_msg "Worker started pid=$$ ppid=${PPID:-0} label=${WORKER_LABEL} staged=${STAGED} target=${TARGET}"

  if [[ "${DELAY_SEC}" != "0" ]]; then
    sleep "${DELAY_SEC}"
  fi

  # Re-verify staged bundle before touching live app
  if [[ ! -d "${STAGED}" ]]; then
    emit_result "FAIL" "reason=staged_missing target=${TARGET}"
    exit 1
  fi
  if ! verify_app_signature_and_ids "${STAGED}"; then
    emit_result "FAIL" "reason=pre_swap_signature_invalid target=${TARGET}"
    exit 1
  fi
  log_msg "Pre-swap signature & Identifier check OK (expected_sha=${expected_sha:-none})"

  # Step 1: Graceful quit of live app (targeted, excluding self PID & swap script)
  if [[ "${SKIP_LAUNCH}" -eq 0 ]]; then
    local live_pids
    live_pids="$(list_target_pids "${TARGET}")"
    if [[ -n "${live_pids}" ]]; then
      log_msg "Requesting graceful quit for target=${TARGET} (pids: ${live_pids})"
      osascript -e 'tell application id "com.botflow.desktop" to quit' >/dev/null 2>&1 \
        || osascript -e 'tell application "BotFlow" to quit' >/dev/null 2>&1 \
        || true
      local waited=0
      while [[ "${waited}" -lt 30 ]]; do
        live_pids="$(list_target_pids "${TARGET}")"
        [[ -z "${live_pids}" ]] && break
        sleep 0.5
        waited=$((waited + 1))
      done
      live_pids="$(list_target_pids "${TARGET}")"
      if [[ -n "${live_pids}" ]]; then
        log_msg "Sending SIGTERM to remaining target pids: ${live_pids}"
        # shellcheck disable=SC2086
        kill -TERM ${live_pids} 2>/dev/null || true
        waited=0
        while [[ "${waited}" -lt 10 ]]; do
          live_pids="$(list_target_pids "${TARGET}")"
          [[ -z "${live_pids}" ]] && break
          sleep 0.5
          waited=$((waited + 1))
        done
      fi
      live_pids="$(list_target_pids "${TARGET}")"
      if [[ -n "${live_pids}" ]]; then
        log_msg "Sending SIGKILL to stubborn target pids: ${live_pids}"
        # shellcheck disable=SC2086
        kill -KILL ${live_pids} 2>/dev/null || true
        sleep 1
      fi
    fi
  fi

  # Step 2: Atomic backup + ditto swap with automatic rollback on failure
  local eff_backup="${BACKUP}"
  if [[ -e "${eff_backup}" ]]; then
    eff_backup="${BACKUP}.$(date '+%Y%m%d_%H%M%S')"
  fi
  mkdir -p "$(dirname "${eff_backup}")" "$(dirname "${TARGET}")"

  rollback_target() {
    log_msg "ROLLBACK: restoring ${eff_backup} -> ${TARGET}"
    rm -rf "${TARGET}" >/dev/null 2>&1 || true
    if [[ "${moved_target}" -eq 1 && -d "${eff_backup}" ]]; then
      mv "${eff_backup}" "${TARGET}" || true
      if [[ "${SKIP_LAUNCH}" -eq 0 ]]; then
        open -a "${TARGET}" >/dev/null 2>&1 || true
      fi
    fi
  }

  if [[ -d "${TARGET}" ]]; then
    mv "${TARGET}" "${eff_backup}"
    moved_target=1
    log_msg "Backed up prior target -> ${eff_backup}"
  fi

  if ! ditto "${STAGED}" "${TARGET}"; then
    rollback_target
    emit_result "FAIL" "reason=ditto_failed_rolled_back target=${TARGET} backup=${eff_backup}"
    exit 1
  fi

  if [[ "${FORCE_VERIFY_FAIL_TEST}" -eq 1 ]]; then
    log_msg "Forced post-swap verification failure requested (--force-verify-fail-test)"
    rollback_target
    emit_result "FAIL" "reason=forced_verify_fail_rolled_back target=${TARGET} backup=${eff_backup}"
    exit 1
  fi

  if [[ "${ALLOW_UNSIGNED_TEST}" -eq 0 || "${FORCE_POST_CODESIGN_TEST}" -eq 1 ]]; then
    if ! verify_app_signature_and_ids "${TARGET}" "${FORCE_POST_CODESIGN_TEST}"; then
      rollback_target
      emit_result "FAIL" "reason=post_swap_codesign_failed_rolled_back target=${TARGET} backup=${eff_backup}"
      exit 1
    fi
  fi

  # Step 3: Assert user data directory untouched
  if [[ "${data_existed_before}" -eq 1 && ! -d "${DATA_DIR}" ]]; then
    rollback_target
    emit_result "FAIL" "reason=data_dir_missing_after_swap target=${TARGET} data_dir=${DATA_DIR}"
    exit 1
  fi

  # Step 4: Verify installed release-manifest.json git_sha matches staged
  local installed_sha
  installed_sha="$(read_manifest_sha "${TARGET}")"
  if [[ -n "${expected_sha}" && "${installed_sha}" != "${expected_sha}" ]]; then
    rollback_target
    emit_result "FAIL" "reason=manifest_sha_mismatch expected=${expected_sha} got=${installed_sha}"
    exit 1
  fi

  # Step 5: Launch & Post-Swap Health Gate
  local running_pids="mock"
  if [[ "${SKIP_LAUNCH}" -eq 0 ]]; then
    open -a "${TARGET}"
    log_msg "Launched ${TARGET}; waiting up to ${HEALTH_TIMEOUT}s for health gate (rpc_port=${RPC_PORT})..."
    local elapsed=0 app_ok=0 core_ok=0 port_ok=0
    while [[ "${elapsed}" -lt "${HEALTH_TIMEOUT}" ]]; do
      running_pids="$(list_target_pids "${TARGET}")"
      app_ok=0
      core_ok=0
      if [[ -n "${running_pids}" ]]; then
        ps_has_cmd "${TARGET}/Contents/MacOS/BotFlow" && app_ok=1 || true
        ps_has_cmd "${TARGET}/Contents/Resources/bin/botflow-core" && core_ok=1 || true
      fi
      if [[ "${SKIP_PORT_CHECK}" -eq 1 ]]; then
        port_ok=1
      elif port_is_listening "${RPC_PORT}"; then
        port_ok=1
      else
        port_ok=0
      fi
      if [[ "${app_ok}" -eq 1 && "${core_ok}" -eq 1 && "${port_ok}" -eq 1 ]]; then
        break
      fi
      sleep 1
      elapsed=$((elapsed + 1))
    done
    if [[ "${app_ok}" -ne 1 || "${core_ok}" -ne 1 || "${port_ok}" -ne 1 ]]; then
      emit_result "FAIL" "reason=health_gate_timeout app_ok=${app_ok} core_ok=${core_ok} port_ok=${port_ok} sha=${installed_sha:-none} target=${TARGET} backup=${eff_backup}"
      exit 1
    fi
  fi

  emit_result "PASS" "sha=${installed_sha:-none} target=${TARGET} backup=${eff_backup} pids=${running_pids// /,}"
}

make_mock_app() {
  local app_path="$1"
  local sha_val="$2"
  mkdir -p "${app_path}/Contents/Resources" "${app_path}/Contents/MacOS"
  printf '{"git_sha":"%s","version":"3.1.0"}\n' "${sha_val}" > "${app_path}/Contents/Resources/release-manifest.json"
  printf '#!/bin/sh\necho mock-%s\n' "${sha_val}" > "${app_path}/Contents/MacOS/MockApp"
  chmod +x "${app_path}/Contents/MacOS/MockApp"
}

wait_for_log_result() {
  local log_file="$1"
  local timeout_sec="$2"
  local i=0
  while [[ "${i}" -lt "${timeout_sec}" ]]; do
    if [[ -f "${log_file}" ]] && grep -q "\[swap_mac_detached\] RESULT=" "${log_file}"; then
      return 0
    fi
    sleep 0.5
    i=$((i + 1))
  done
  return 1
}

wait_for_launchd_clean() {
  local label="$1"
  local i=0
  while [[ "${i}" -lt 20 ]]; do
    if ! launchctl list 2>/dev/null | grep -F "${label}" >/dev/null; then
      return 0
    fi
    sleep 0.5
    i=$((i + 1))
  done
  return 1
}

run_self_test() {
  SELF_TEST_DIR="$(abs_norm_path "${SELF_TEST_DIR}")"
  rm -rf "${SELF_TEST_DIR}"
  mkdir -p "${SELF_TEST_DIR}"
  log_msg "=== DAO-183 --self-test starting in ${SELF_TEST_DIR} (0 touch to /Applications/BotFlow.app) ==="

  local live_before live_after
  live_before="$(pgrep -f "/Applications/BotFlow.app/" 2>/dev/null | tr '\n' ',' || true)"

  # --- Case 1: Pre-flight fail-closed checks (staged == target; unsigned without --allow-unsigned-test) ---
  local pf_app="${SELF_TEST_DIR}/pf/MockApp.app"
  make_mock_app "${pf_app}" "pf_sha_0000"
  if "${SCRIPT_REAL}" --staged "${pf_app}" --target "${pf_app}" --allow-unsigned-test >/dev/null 2>&1; then
    die "Self-test Case 1a FAILED: staged == target was not rejected"
  fi
  if "${SCRIPT_REAL}" --staged "${pf_app}" --target "${SELF_TEST_DIR}/pf/Other.app" --log "${SELF_TEST_DIR}/pf/pf.log" >/dev/null 2>&1; then
    die "Self-test Case 1b FAILED: unsigned app without --allow-unsigned-test was not rejected"
  fi
  log_msg "[PASS] Self-test Case 1: pre-flight fail-closed (same-path & unsigned codesign) rejected cleanly"

  # --- Case 2: Real launchctl bootstrap gui/$(id -u) + immediate parent kill -9 $$ survival ---
  local c2_dir="${SELF_TEST_DIR}/case2_sigkill"
  local c2_staged="${c2_dir}/staged/MockApp.app"
  local c2_target="${c2_dir}/target/MockApp.app"
  local c2_backup="${c2_dir}/backup/MockApp.app"
  local c2_data="${c2_dir}/data"
  local c2_log="${c2_dir}/swap_c2.log"
  local c2_out="${c2_dir}/dispatch_c2.out"
  mkdir -p "${c2_data}"
  echo "preserve-me-bf1135" > "${c2_data}/sentinel.txt"
  make_mock_app "${c2_target}" "old_sha_1111"
  make_mock_app "${c2_staged}" "new_sha_2222"

  set +e
  bash -c '
    set -euo pipefail
    "'"${SCRIPT_REAL}"'" \
      --staged "'"${c2_staged}"'" \
      --target "'"${c2_target}"'" \
      --backup "'"${c2_backup}"'" \
      --data-dir "'"${c2_data}"'" \
      --log "'"${c2_log}"'" \
      --work-tmp "'"${c2_dir}"'" \
      --allow-unsigned-test --skip-launch --skip-port-check --delay-sec 1 \
      > "'"${c2_out}"'"
    kill -9 $$
  ' >/dev/null 2>&1
  local kill_rc=$?
  set -e
  [[ "${kill_rc}" -eq 137 ]] || die "Self-test Case 2 expected parent SIGKILL rc=137, got ${kill_rc}"

  local disp_line c2_label c2_plist
  disp_line="$(cat "${c2_out}")"
  c2_label="$(printf '%s\n' "${disp_line}" | sed -n 's/.*label=\([^ ]*\).*/\1/p')"
  c2_plist="$(printf '%s\n' "${disp_line}" | sed -n 's/.*plist=\([^ ]*\).*/\1/p')"
  [[ -n "${c2_label}" && -n "${c2_plist}" ]] || die "Self-test Case 2 missing label/plist in: ${disp_line}"

  wait_for_log_result "${c2_log}" 30 || { cat "${c2_log}" 2>/dev/null || true; die "Self-test Case 2 timed out waiting for launchd worker"; }
  grep -q "\[swap_mac_detached\] RESULT=PASS sha=new_sha_2222" "${c2_log}" \
    || { cat "${c2_log}"; die "Self-test Case 2 did not produce RESULT=PASS"; }

  [[ "$(read_manifest_sha "${c2_target}")" == "new_sha_2222" ]] || die "Self-test Case 2 target SHA not updated"
  [[ "$(read_manifest_sha "${c2_backup}")" == "old_sha_1111" ]] || die "Self-test Case 2 backup SHA mismatch"
  [[ "$(cat "${c2_data}/sentinel.txt")" == "preserve-me-bf1135" ]] || die "Self-test Case 2 data sentinel altered"
  [[ ! -e "${c2_plist}" ]] || die "Self-test Case 2 transient plist left behind: ${c2_plist}"
  wait_for_launchd_clean "${c2_label}" || die "Self-test Case 2 launchd label not cleaned: ${c2_label}"
  log_msg "[PASS] Self-test Case 2: launchd worker survived parent kill -9 (rc=137), swapped MockApp (old_sha_1111 -> new_sha_2222), preserved backup & data, 0 plist/launchd leftovers"

  # --- Case 3: Automatic Rollback on Forced Post-Swap Verify Failure ---
  local c3_dir="${SELF_TEST_DIR}/case3_rollback"
  local c3_staged="${c3_dir}/staged/MockApp.app"
  local c3_target="${c3_dir}/target/MockApp.app"
  local c3_backup="${c3_dir}/backup/MockApp.app"
  local c3_data="${c3_dir}/data"
  local c3_log="${c3_dir}/swap_c3.log"
  mkdir -p "${c3_data}"
  make_mock_app "${c3_target}" "stable_before_rb"
  make_mock_app "${c3_staged}" "bad_new_build"

  local disp3 c3_label c3_plist
  disp3="$("${SCRIPT_REAL}" \
    --staged "${c3_staged}" \
    --target "${c3_target}" \
    --backup "${c3_backup}" \
    --data-dir "${c3_data}" \
    --log "${c3_log}" \
    --work-tmp "${c3_dir}" \
    --allow-unsigned-test --skip-launch --skip-port-check --force-verify-fail-test)"
  c3_label="$(printf '%s\n' "${disp3}" | sed -n 's/.*label=\([^ ]*\).*/\1/p')"
  c3_plist="$(printf '%s\n' "${disp3}" | sed -n 's/.*plist=\([^ ]*\).*/\1/p')"

  wait_for_log_result "${c3_log}" 30 || { cat "${c3_log}" 2>/dev/null || true; die "Self-test Case 3 timed out"; }
  grep -q "\[swap_mac_detached\] RESULT=FAIL reason=forced_verify_fail_rolled_back" "${c3_log}" \
    || { cat "${c3_log}"; die "Self-test Case 3 missing rollback FAIL receipt"; }
  [[ "$(read_manifest_sha "${c3_target}")" == "stable_before_rb" ]] || die "Self-test Case 3 rollback did not restore stable_before_rb!"
  [[ ! -e "${c3_plist}" ]] || die "Self-test Case 3 transient plist left behind: ${c3_plist}"
  wait_for_launchd_clean "${c3_label}" || die "Self-test Case 3 launchd label not cleaned: ${c3_label}"
  log_msg "[PASS] Self-test Case 3: automatic rollback restored stable_before_rb cleanly with 0 plist/launchd leftovers"

  # --- Case 3b: Real post-swap codesign failure inside verify_app_signature_and_ids() triggers rollback_target ---
  local c3b_dir="${SELF_TEST_DIR}/case3b_codesign_rollback"
  local c3b_staged="${c3b_dir}/staged/MockApp.app"
  local c3b_target="${c3b_dir}/target/MockApp.app"
  local c3b_backup="${c3b_dir}/backup/MockApp.app"
  local c3b_data="${c3b_dir}/data"
  local c3b_log="${c3b_dir}/swap_c3b.log"
  mkdir -p "${c3b_data}"
  make_mock_app "${c3b_target}" "stable_before_rb_3b"
  make_mock_app "${c3b_staged}" "unsigned_new_build_3b"

  local disp3b c3b_label c3b_plist
  disp3b="$("${SCRIPT_REAL}" \
    --staged "${c3b_staged}" \
    --target "${c3b_target}" \
    --backup "${c3b_backup}" \
    --data-dir "${c3b_data}" \
    --log "${c3b_log}" \
    --work-tmp "${c3b_dir}" \
    --allow-unsigned-test --force-post-codesign-test --skip-launch --skip-port-check)"
  c3b_label="$(printf '%s\n' "${disp3b}" | sed -n 's/.*label=\([^ ]*\).*/\1/p')"
  c3b_plist="$(printf '%s\n' "${disp3b}" | sed -n 's/.*plist=\([^ ]*\).*/\1/p')"

  wait_for_log_result "${c3b_log}" 30 || { cat "${c3b_log}" 2>/dev/null || true; die "Self-test Case 3b timed out"; }
  grep -q "\[swap_mac_detached\] RESULT=FAIL reason=post_swap_codesign_failed_rolled_back" "${c3b_log}" \
    || { cat "${c3b_log}"; die "Self-test Case 3b missing post_swap_codesign_failed_rolled_back receipt"; }
  [[ "$(read_manifest_sha "${c3b_target}")" == "stable_before_rb_3b" ]] || die "Self-test Case 3b rollback did not restore stable_before_rb_3b!"
  [[ ! -e "${c3b_plist}" ]] || die "Self-test Case 3b transient plist left behind: ${c3b_plist}"
  wait_for_launchd_clean "${c3b_label}" || die "Self-test Case 3b launchd label not cleaned: ${c3b_label}"
  log_msg "[PASS] Self-test Case 3b: real post-swap codesign failure returned 1 (no die/exit bypass), ran rollback_target, restored stable_before_rb_3b, emitted reason=post_swap_codesign_failed_rolled_back with 0 leftovers"

  # --- Case 4: Dry-run preview check ---
  "${SCRIPT_REAL}" --staged "${c2_staged}" --target "${c2_target}" --allow-unsigned-test --dry-run --log "${SELF_TEST_DIR}/dry.log" >/dev/null
  log_msg "[PASS] Self-test Case 4: --dry-run preview PASS"

  # --- Case 5: list_target_pids & ps_has_cmd live PID detection under set -euo pipefail (0 SIGPIPE) ---
  local c5_app="${SELF_TEST_DIR}/case5_pids/ProbeApp.app"
  local c5_bin="${c5_app}/Contents/MacOS/ProbeApp"
  mkdir -p "${c5_app}/Contents/MacOS"
  cat > "${c5_bin}" <<'EOF'
#!/bin/sh
sleep 30
EOF
  chmod +x "${c5_bin}"
  "${c5_bin}" &
  local c5_pid=$!
  sleep 0.2
  local found_pids
  found_pids="$(list_target_pids "${c5_app}")"
  local has_cmd_rc=0
  ps_has_cmd "${c5_bin}" || has_cmd_rc=$?
  pkill -KILL -P "${c5_pid}" 2>/dev/null || true
  kill -KILL "${c5_pid}" 2>/dev/null || true
  wait "${c5_pid}" 2>/dev/null || true
  [[ " ${found_pids} " == *" ${c5_pid} "* ]] || die "Self-test Case 5 FAILED: list_target_pids('${c5_app}')='${found_pids}' missing pid=${c5_pid}"
  [[ "${has_cmd_rc}" -eq 0 ]] || die "Self-test Case 5 FAILED: ps_has_cmd('${c5_bin}') returned ${has_cmd_rc}"
  log_msg "[PASS] Self-test Case 5: list_target_pids & ps_has_cmd detected live test pid=${c5_pid} with 0 SIGPIPE under set -euo pipefail"

  # --- Global leftover & live-app integrity check ---
  local leftovers tmp_leftovers
  leftovers="$(launchctl list 2>/dev/null | grep "com\.botflow\.desktop\.swap\." || true)"
  [[ -z "${leftovers}" ]] || die "Leftover launchctl swap jobs detected: ${leftovers}"
  tmp_leftovers="$(find /tmp -maxdepth 1 -name 'com.botflow.desktop.swap.*' 2>/dev/null || true)"
  [[ -z "${tmp_leftovers}" ]] || die "Leftover /tmp swap dirs/files detected: ${tmp_leftovers}"
  live_after="$(pgrep -f "/Applications/BotFlow.app/" 2>/dev/null | tr '\n' ',' || true)"
  log_msg "[PASS] Self-test ALL PASSED (launchctl_leftovers=0, tmp_leftovers=0, live_app_pids_before=[${live_before}] after=[${live_after}])"
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --self-test) MODE="self-test"; shift ;;
    --work-dir) SELF_TEST_DIR="$2"; shift 2 ;;
    --worker) MODE="worker"; shift ;;
    --label) WORKER_LABEL="$2"; shift 2 ;;
    --plist) WORKER_PLIST="$2"; shift 2 ;;
    --plist-dir) WORKER_PLIST_DIR="$2"; shift 2 ;;
    --launchd-log) WORKER_LAUNCHD_LOG="$2"; shift 2 ;;
    --staged) STAGED="$2"; shift 2 ;;
    --target) TARGET="$2"; shift 2 ;;
    --backup) BACKUP="$2"; shift 2 ;;
    --data-dir) DATA_DIR="$2"; shift 2 ;;
    --log) LOG_PATH="$2"; shift 2 ;;
    --work-tmp) WORK_TMP="$2"; shift 2 ;;
    --rpc-port) RPC_PORT="$2"; shift 2 ;;
    --health-timeout) HEALTH_TIMEOUT="$2"; shift 2 ;;
    --delay-sec) DELAY_SEC="$2"; shift 2 ;;
    --dry-run) DRY_RUN=1; shift ;;
    --skip-port-check) SKIP_PORT_CHECK=1; shift ;;
    --skip-launch) SKIP_LAUNCH=1; shift ;;
    --allow-unsigned-test) ALLOW_UNSIGNED_TEST=1; shift ;;
    --force-verify-fail-test) FORCE_VERIFY_FAIL_TEST=1; shift ;;
    --force-post-codesign-test) FORCE_POST_CODESIGN_TEST=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) die "Unknown option: $1" ;;
  esac
done

case "${MODE}" in
  dispatch) run_dispatch ;;
  worker) run_worker ;;
  self-test) run_self_test ;;
  *) die "Invalid mode: ${MODE}" ;;
esac
