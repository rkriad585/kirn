#!/usr/bin/env bash
# Phase 11 acceptance: approachable block closures and structured errors.
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/_common.sh"

echo "=== gate 11: ergonomics ==="
out="$TMP/ergonomics.out"
if ! "$CR" "$ROOT/examples/93_ergonomics.kn" >"$out" 2>&1; then
    cat "$out"
    report FAIL "examples/93_ergonomics.kn"
    exit 1
fi
grep -Fq 'doubled: [2, 4, 6]' "$out"
grep -Fq "chain: ['loading', 'root']" "$out"
grep -Fq 'source: true' "$out"
"$CC" "$ROOT/examples/93_ergonomics.kn" >/dev/null
report PASS "block closures + error source chain"
echo "GATE RESULT: 1 passed, 0 failed, 0 hung"
