#!/usr/bin/env bash
# Phase 14 cycle-collection gate.
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/_common.sh"
GATE_START=${GATE_START:-$(date +%s)}

echo "=== gate 14: periodic GC ==="
periodic="$TMP/gc-periodic"
if "$KIRN" run --gc "$ROOT/tests/vm_parity/gc_periodic.kn" >"$periodic" 2>&1; then
    collected="$(tail -1 "$periodic")"
    if [[ "$collected" =~ ^[0-9]+$ ]] &&
       [ "$collected" -gt 0 ] && [ "$collected" -lt 300 ]; then
        report PASS "periodic cycle collection" "reclaimed cycles before explicit gc_collect (remaining=$collected)"
    else
        report FAIL "periodic cycle collection" "expected a partial periodic reclaim count, got '$collected'"
    fi
else
    report FAIL "periodic cycle collection" "--gc fixture failed: $(tail -1 "$periodic")"
fi

explicit="$TMP/gc-explicit"
if "$KIRN" run --gc "$ROOT/examples/90_gc_cycle.kn" >"$explicit" 2>&1 &&
   grep -Eq '^[0-9]+$' <(tail -1 "$explicit"); then
    report PASS "explicit cycle collection" "gc_collect remains available after periodic collection"
else
    report FAIL "explicit cycle collection" "cycle fixture did not complete"
fi

GATE_END=$(date +%s)
GATE_DUR=$((GATE_END - GATE_START))
echo "GATE RESULT: $pass passed, $fail failed, $hung hung, ${GATE_DUR}s took"
[ "$fail" -eq 0 ] || exit 1
