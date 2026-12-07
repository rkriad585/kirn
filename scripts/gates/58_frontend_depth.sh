#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CHECKER="${KIRN_CHECKER:-$ROOT/build/kirnc}"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/kirn-depth.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

python3 - "$TMP/deep.kn" <<'PY'
import sys
path = sys.argv[1]
with open(path, "w", encoding="utf-8") as out:
    out.write("fn main() -> none { print(" + "(" * 600 + "1" + ")" * 600 + "); }\n")
PY

set +e
output="$($CHECKER check "$TMP/deep.kn" 2>&1)"
rc=$?
set -e

if [ "$rc" -eq 139 ] || [ "$rc" -eq 134 ] || [ "$rc" -eq 11 ]; then
    echo "FAIL frontend depth: checker crashed (rc=$rc)" >&2
    exit 1
fi
if ! printf '%s\n' "$output" | grep -Fq 'nesting too deep'; then
    echo "FAIL frontend depth: missing bounded-nesting diagnostic" >&2
    printf '%s\n' "$output" >&2
    exit 1
fi
echo "PASS frontend depth: bounded parser diagnostic"
