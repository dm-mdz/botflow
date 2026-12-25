#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TABLET_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
CLIENTS_ROOT="$(cd "${TABLET_ROOT}/.." && pwd)"
REPO_ROOT="$(cd "${CLIENTS_ROOT}/.." && pwd)"
DESKTOP_UI_DIR="${CLIENTS_ROOT}/desktop/ui"
DIST_DIR="${DESKTOP_UI_DIR}/dist"
SHIM_SRC="${TABLET_ROOT}/bridge/bf_tablet_host_shim.js"

bash "${REPO_ROOT}/packaging/common/check_fresh_baseline.sh" "${REPO_ROOT}"

if [[ "${1:-}" == "--build" ]]; then
  (cd "${DESKTOP_UI_DIR}" && npm run build)
fi

if [[ ! -d "${DIST_DIR}" ]]; then
  echo "desktop ui dist not found at ${DIST_DIR}. Pass --build or build clients/desktop/ui first." >&2
  exit 1
fi
if [[ ! -f "${SHIM_SRC}" ]]; then
  echo "tablet host shim not found at ${SHIM_SRC}" >&2
  exit 1
fi

TARGETS=(
  "${TABLET_ROOT}/ios/Resources/desktop_ui"
  "${TABLET_ROOT}/android/app/src/main/assets/desktop_ui"
)

for target in "${TARGETS[@]}"; do
  rm -rf "${target}"
  mkdir -p "${target}"
  cp -R "${DIST_DIR}/." "${target}/"
  cp "${SHIM_SRC}" "${target}/bf_tablet_host_shim.js"
  echo "Synced desktop dist + shim -> ${target}"
done
