#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${KIRN_BUILD_DIR:-$ROOT/build}"
KIRN="$BUILD_DIR/kirn"
[ -x "$KIRN" ] || { echo "missing executable: $KIRN" >&2; exit 1; }

echo "=== gate 15: customer journey ==="
python3 "$ROOT/scripts/cje_smoke.py" --kirn "$KIRN"
echo "GATE RESULT: CJE Linux smoke passed"
