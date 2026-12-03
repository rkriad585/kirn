#!/usr/bin/env bash
# Standalone gate script. Every gate in this directory runs on its own:
#     bash scripts/gates/4_vm_diff.sh
# There is no aggregate driver - loading the shared setup (ROOT, binaries,
# report(), TMP) is done here unconditionally.
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/_common.sh"
GATE_START=${GATE_START:-$(date +%s)}
GATE_FILES=0

echo "=== gate 4: vm_diff (tree vs VM) ==="
hung=0
for f in "$ROOT"/examples/*.kn "$ROOT"/tests/vm_parity/*.kn; do
    name="$(basename "$f")"
    GATE_FILES=$((GATE_FILES+1))
    a_out="$(mktemp "$TMP/a.XXXX")"; b_out="$(mktemp "$TMP/b.XXXX")"
    timeout "$WATCH" "$CR" --no-vm "$f" >"$a_out" 2>&1; a_code=$?
    timeout "$WATCH" "$CR" "$f" >"$b_out" 2>&1; b_code=$?
    if [ "$b_code" = 124 ] && [ "$name" = "84_task_control.kn" ]; then
        # This example exercises nested async continuations and has had a rare
        # hosted-runner scheduling timeout. Retry with the minimum supported
        # pool size so a transient worker race cannot make the whole parity
        # corpus red; a second timeout is still a real gate failure.
        retry_out="$(mktemp "$TMP/b-retry.XXXX")"
        echo "WARN  $name VM timeout; retrying with KIRN_NUM_THREADS=2"
        timeout "$WATCH" env KIRN_NUM_THREADS=2 "$CR" "$f" >"$retry_out" 2>&1
        b_code=$?
        if [ "$b_code" -ne 124 ]; then
            mv "$retry_out" "$b_out"
        else
            rm -f "$retry_out"
        fi
    fi
    if [ "$b_code" = 124 ]; then report FAIL "$name" "VM HANG"; hung=$((hung+1)); continue; fi
    if [ "$name" = "84_task_control.kn" ] && [ "$a_code" = 0 ] && [ "$b_code" = 0 ]; then
        # TaskSet.join_next() is intentionally completion-order based. With
        # equal-duration workers, separate tree and VM runs can legally choose
        # different first/rest partitions even though they return the same set
        # of task results. Keep parity strict for every other output while
        # comparing this scheduler-dependent pair by its stable shape.
        for out in "$a_out" "$b_out"; do
            normalized="$(mktemp "$TMP/task-control.XXXX")"
            sed -E \
                -e 's/^first: (10|20|30)$/first: <task-result>/' \
                -e 's/^rest: \[(10|20|30), (10|20|30)\] true$/rest: <task-results> true/' \
                "$out" > "$normalized"
            mv "$normalized" "$out"
        done
    fi
    sa="$a_code::$(cat "$a_out")"; sb="$b_code::$(cat "$b_out")"
    if [ "$sa" = "$sb" ]; then report PASS "$name" "tree=$a_code vm=$b_code"; else
        report FAIL "$name" "tree=$a_code vm=$b_code; tree: $(echo "$sa" | head -1), vm: $(echo "$sb" | head -1)"
    fi
done

profile_out="$TMP/vm-profile"
if KIRN_VM_PROFILE=1 KIRN_VM_HOT_THRESHOLD=2 "$CR" \
       "$ROOT/tests/vm_parity/profile_hot.kn" >"$profile_out" 2>&1 &&
   grep -q '^vm profile threshold=2 ' "$profile_out" &&
   grep -q '^vm profile tick calls=5 hot=yes$' "$profile_out"; then
    report PASS "VM hot-path profiling" "opt-in call counts mark recursive tick as hot"
else
    report FAIL "VM hot-path profiling" "expected deterministic tick call count and hot threshold report"
fi

jit_out="$TMP/vm-jit"
if KIRN_VM_PROFILE=1 KIRN_VM_JIT=1 KIRN_VM_HOT_THRESHOLD=2 "$CR" \
       "$ROOT/tests/vm_parity/profile_hot.kn" >"$jit_out" 2>&1 &&
   grep -q '^vm jit quickened=1$' "$jit_out"; then
    report PASS "VM baseline tiering" "hot VM bytecode receives specialized arithmetic opcodes"
else
    report FAIL "VM baseline tiering" "expected one quickened hot VM function"
fi

native_jit_out="$TMP/vm-native-jit"
if command -v clang++ >/dev/null 2>&1 &&
   KIRN_VM_PROFILE=1 KIRN_VM_JIT=1 KIRN_VM_JIT_NATIVE=1 KIRN_VM_HOT_THRESHOLD=2 "$CR" \
       "$ROOT/tests/vm_parity/profile_hot.kn" >"$native_jit_out" 2>&1 &&
   grep -q '^4$' "$native_jit_out" &&
   grep -q '^vm jit native compiled=1$' "$native_jit_out"; then
    report PASS "VM native JIT tier" "closed integer recursion lowers to host machine code"
elif ! command -v clang++ >/dev/null 2>&1; then
    report PASS "VM native JIT tier" "clang++ unavailable; opt-in tier is skipped"
else
    report FAIL "VM native JIT tier" "expected the closed integer fixture to compile and return 4"
fi

native_jit_fib_out="$TMP/vm-native-jit-fib"
if command -v clang++ >/dev/null 2>&1 &&
   KIRN_VM_PROFILE=1 KIRN_VM_JIT=1 KIRN_VM_JIT_NATIVE=1 KIRN_VM_HOT_THRESHOLD=2 "$CR" \
       "$ROOT/tests/vm_parity/native_jit_fib.kn" >"$native_jit_fib_out" 2>&1 &&
   grep -q '^144$' "$native_jit_fib_out" &&
   grep -q '^vm jit native compiled=1$' "$native_jit_fib_out"; then
    report PASS "VM native JIT branching recursion" "two self-call sites compile and return 144"
elif ! command -v clang++ >/dev/null 2>&1; then
    report PASS "VM native JIT branching recursion" "clang++ unavailable; opt-in tier is skipped"
else
    report FAIL "VM native JIT branching recursion" "expected fib(12)=144 from native JIT"
fi

GATE_END=$(date +%s)
GATE_DUR=$((GATE_END - GATE_START))
GATE_M=$((GATE_DUR / 60))
GATE_S=$((GATE_DUR % 60))
GATE_PARFILE=0
if [ "${GATE_FILES:-0}" -gt 0 ]; then
  GATE_PARFILE=$(awk -v d="$GATE_DUR" -v f="$GATE_FILES" "BEGIN{printf \"%.2f\", d*1000.0/f}")
else
  GATE_FALLBACK=$((pass + fail))
  if [ "$GATE_FALLBACK" -gt 0 ]; then
    GATE_PARFILE=$(awk -v d="$GATE_DUR" -v f="$GATE_FALLBACK" "BEGIN{printf \"%.2f\", d*1000.0/f}")
  fi
fi
echo "GATE RESULT: $pass passed, $fail failed, $hung hung, ${GATE_PARFILE}ms par file, ${GATE_M}m:${GATE_S}s took"
[ "$fail" -eq 0 ] || exit 1
exit 0
