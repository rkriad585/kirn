#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${KIRN_BUILD_DIR:-$ROOT/build}"
KIRN_RUNNER="$BUILD_DIR/kirnrun"
[ -x "$KIRN_RUNNER" ] || { echo "missing executable: $KIRN_RUNNER" >&2; exit 1; }

echo "=== gate 4b: randomized VM differential corpus ==="
KIRN_RUNNER="$KIRN_RUNNER" python3 "$ROOT/scripts/gates/4_vm_fuzz.py"
echo "GATE RESULT: randomized tree/VM corpus passed"
