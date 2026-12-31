#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../../.." && pwd)"
DIST_DIR="${1:-${REPO_ROOT}/packages/ui/dist}"
TARGET_DIR="${SCRIPT_DIR}/entry/src/main/resources/rawfile/desktop_ui"
SHIM_SRC="${REPO_ROOT}/clients/mobile_shells/bridge/bf_mobile_host_shim.js"

if [[ ! -d "${DIST_DIR}" ]]; then
  echo "ERROR: desktop_ui dist not found at ${DIST_DIR}" >&2
  exit 1
fi
if [[ ! -f "${SHIM_SRC}" ]]; then
  echo "ERROR: canonical mobile host shim not found at ${SHIM_SRC}" >&2
  exit 1
fi
rm -rf "${TARGET_DIR}"
mkdir -p "${TARGET_DIR}"
cp -R "${DIST_DIR}/." "${TARGET_DIR}/"
cp "${SHIM_SRC}" "${TARGET_DIR}/bf_mobile_host_shim.js"
echo "Synced desktop_ui + bf_mobile_host_shim.js -> ${TARGET_DIR}"
