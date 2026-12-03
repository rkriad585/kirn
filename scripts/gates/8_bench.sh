#!/usr/bin/env bash
# Phase 8 acceptance: benchmark output is machine-readable and native release
# execution retains a conservative advantage over the bundled VM.
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/_common.sh"

echo "=== gate 8: benchmark regression budget ==="
json="$TMP/kirn-bench.json"
if ! bash "$ROOT/scripts/bench_linux.sh" --runs 1 --json "$json" >"$TMP/bench.log" 2>&1; then
    cat "$TMP/bench.log"
    report FAIL "scripts/bench_linux.sh"
    exit 1
fi
python3 - "$json" <<'PY'
import json
import sys

rows = [json.loads(line) for line in open(sys.argv[1]) if line.strip()]
runs = {(row["language"], row["phase"]): row["median_seconds"] for row in rows}
native = runs.get(("kirn", "run"))
vm = runs.get(("kirn_vm", "run"))
if native is None or vm is None or native <= 0 or vm <= 0:
    raise SystemExit("benchmark JSON lacks positive kirn/native VM run medians")
ratio = native / vm
print(f"native={native:.6f}s vm={vm:.6f}s ratio={ratio:.3f}")
# The budget is intentionally wide to survive shared CI runners while still
# detecting a fallback from native release code to the interpreter.
if ratio >= 0.75:
    raise SystemExit("native release regression: ratio must stay below 0.75")
PY
report PASS "native release benchmark budget"
echo "GATE RESULT: 1 passed, 0 failed, 0 hung"
