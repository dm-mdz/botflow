#!/usr/bin/env bash
set -euo pipefail

# BotFlow P0 Baseline Freshness Gate (#32761)
# Physically blocks packaging / flashing / dist-sync from stale commits that
# do not descend from origin/feat/bf609-win-parity.
#
# Usage:
#   check_fresh_baseline.sh [repo_root] [target_ref]
#
# Environment:
#   BOTFLOW_BASELINE_REF  Required ancestor ref (default: origin/feat/bf609-win-parity)

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DEFAULT_REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

REPO_ROOT="${1:-${DEFAULT_REPO_ROOT}}"
TARGET_REF="${2:-HEAD}"
BASELINE_REF="${BOTFLOW_BASELINE_REF:-origin/feat/bf609-win-parity}"

if [[ ! -d "${REPO_ROOT}" ]]; then
  echo "[baseline-guard] ERROR: repository directory not found: ${REPO_ROOT}" >&2
  exit 1
fi

if ! git -C "${REPO_ROOT}" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
  echo "[baseline-guard] ERROR: not a git worktree: ${REPO_ROOT}" >&2
  exit 1
fi

if ! BASELINE_SHA="$(git -C "${REPO_ROOT}" rev-parse --verify "${BASELINE_REF}^{commit}" 2>/dev/null)"; then
  echo "[baseline-guard] ERROR: baseline ref '${BASELINE_REF}' not found. Run: git fetch origin feat/bf609-win-parity" >&2
  exit 1
fi

if ! TARGET_SHA="$(git -C "${REPO_ROOT}" rev-parse --verify "${TARGET_REF}^{commit}" 2>/dev/null)"; then
  echo "[baseline-guard] ERROR: target ref '${TARGET_REF}' cannot be resolved." >&2
  exit 1
fi

if ! git -C "${REPO_ROOT}" merge-base --is-ancestor "${BASELINE_REF}" "${TARGET_REF}"; then
  COMMON_SHA="$(git -C "${REPO_ROOT}" merge-base "${BASELINE_REF}" "${TARGET_REF}" 2>/dev/null || echo 'none')"
  echo "[baseline-guard] ERROR: stale baseline blocked!" >&2
  echo "[baseline-guard]   target  (${TARGET_REF}): ${TARGET_SHA}" >&2
  echo "[baseline-guard]   require (${BASELINE_REF}): ${BASELINE_SHA}" >&2
  echo "[baseline-guard]   merge-base: ${COMMON_SHA}" >&2
  echo "[baseline-guard] Refusing to package/install from a commit missing ${BASELINE_REF}." >&2
  echo "[baseline-guard] Rebase onto ${BASELINE_REF} first: git fetch origin feat/bf609-win-parity && git rebase ${BASELINE_REF}" >&2
  exit 1
fi

echo "[baseline-guard] PASS: ${TARGET_REF} (${TARGET_SHA:0:8}) contains ${BASELINE_REF} (${BASELINE_SHA:0:8})"
