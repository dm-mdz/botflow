#!/usr/bin/env bash
set -euo pipefail
# Convenience wrapper for macOS arm64 DMG packaging (delegates to build_mac.sh).
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
exec "${SCRIPT_DIR}/build_mac.sh" "$@"
