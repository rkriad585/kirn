#!/usr/bin/env bash
# Phase 12 borrow-check gate.
# Verifies that normal checking remains permissive while --strict runs the
# verified HIR -> MIR -> borrowck pipeline and preserves source diagnostics.
set -u
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/_common.sh"

echo "=== gate 12: strict MIR borrow checking ==="

positive="$ROOT/tests/borrow/positive_local_deref.kn"
if "$KN" check --strict "$positive" >"$TMP/borrow-positive.log" 2>&1; then
    report PASS "strict positive" "local borrow remains valid in scope"
else
    report FAIL "strict positive" "$(head -1 "$TMP/borrow-positive.log")"
fi

if "$KN" check "$ROOT/tests/borrow/positive_checked.kn" >"$TMP/borrow-checked-positive.log" 2>&1; then
    report PASS "checked attribute" "@checked enables the strict pipeline for valid borrows"
else
    report FAIL "checked attribute" "$(head -1 "$TMP/borrow-checked-positive.log")"
fi

if "$KN" check --strict "$ROOT/tests/borrow/positive_incoming_pointer.kn" >"$TMP/borrow-pointer.log" 2>&1; then
    report PASS "incoming pointer" "unproven external pointer provenance is accepted"
else
    report FAIL "incoming pointer" "$(head -1 "$TMP/borrow-pointer.log")"
fi

if "$KN" check --strict "$ROOT/tests/borrow/positive_borrow_release.kn" >"$TMP/borrow-release.log" 2>&1; then
    report PASS "borrow release" "del ends the owning local region"
else
    report FAIL "borrow release" "$(head -1 "$TMP/borrow-release.log")"
fi

if "$KN" check --strict "$ROOT/tests/borrow/positive_mut_borrow.kn" >"$TMP/borrow-mut-positive.log" 2>&1; then
    report PASS "mutable borrow" "exclusive borrow is valid without an alias"
else
    report FAIL "mutable borrow" "$(head -1 "$TMP/borrow-mut-positive.log")"
fi

if "$KN" check --strict "$ROOT/tests/borrow/positive_mut_type.kn" >"$TMP/borrow-mut-type.log" 2>&1; then
    report PASS "mutable reference type" "&mut survives AST, semantic, and MIR lowering"
else
    report FAIL "mutable reference type" "$(head -1 "$TMP/borrow-mut-type.log")"
fi

if "$KN" check --strict "$ROOT/tests/borrow/positive_ref_call.kn" >"$TMP/borrow-ref-call.log" 2>&1; then
    report PASS "reference call boundary" "direct &mut parameter accepts a scoped borrow"
else
    report FAIL "reference call boundary" "$(head -1 "$TMP/borrow-ref-call.log")"
fi

if "$KN" check --strict "$ROOT/tests/borrow/positive_mut_write.kn" >"$TMP/borrow-mut-write.log" 2>&1; then
    report PASS "mutable deref write" "&mut supports assignment through *p"
else
    report FAIL "mutable deref write" "$(head -1 "$TMP/borrow-mut-write.log")"
fi

if "$KN" check --strict "$ROOT/tests/borrow/positive_nll_after_last_use.kn" >"$TMP/borrow-nll.log" 2>&1; then
    report PASS "borrow last-use" "region ends after the final derived-value use"
else
    report FAIL "borrow last-use" "$(head -1 "$TMP/borrow-nll.log")"
fi

if "$KN" check --strict "$ROOT/tests/borrow/positive_loop_nll.kn" >"$TMP/borrow-loop-nll.log" 2>&1; then
    report PASS "loop borrow release" "region release remains correct across a back-edge"
else
    report FAIL "loop borrow release" "$(head -1 "$TMP/borrow-loop-nll.log")"
fi

if "$KN" check --strict "$ROOT/tests/borrow/positive_disjoint_fields.kn" >"$TMP/borrow-fields.log" 2>&1; then
    report PASS "disjoint field borrow" "field projections do not alias unrelated fields"
else
    report FAIL "disjoint field borrow" "$(head -1 "$TMP/borrow-fields.log")"
fi

if "$KN" check --strict "$ROOT/tests/borrow/positive_disjoint_indices.kn" >"$TMP/borrow-indices.log" 2>&1; then
    report PASS "disjoint index borrow" "constant index projections remain distinct"
else
    report FAIL "disjoint index borrow" "$(head -1 "$TMP/borrow-indices.log")"
fi

for spec in \
    "negative_call_local.kn:borrow passed to a call" \
    "negative_alias_after_owner.kn:cannot mutate a local while it is borrowed" \
    "negative_shared_during_mut.kn:cannot create a shared borrow while the local is mutably borrowed" \
    "negative_mut_alias.kn:cannot create a mutable borrow while the local is borrowed" \
    "negative_field_alias.kn:cannot mutate a local while it is borrowed" \
    "negative_index_alias.kn:cannot mutate a local while it is borrowed" \
    "negative_ref_return_call.kn:borrow passed to a call" \
    "negative_ref_forward_call.kn:borrow passed to a call" \
    "negative_ref_aggregate_return.kn:any/dynamic is not allowed in strict mode" \
    "negative_ref_field_store.kn:borrow passed to a call" \
    "negative_ref_index_store.kn:borrow passed to a call" \
    "negative_ref_closure_capture.kn:borrow passed to a call" \
    "negative_ref_bucket_escape.kn:borrow passed to a call" \
    "negative_comprehension_escape.kn:borrow passed to a call" \
    "negative_branch_join_alias.kn:cannot mutate a local while it is borrowed" \
    "negative_loop_alias.kn:cannot mutate a local while it is borrowed" \
    "negative_closure_capture.kn:borrow captured by a closure" \
    "negative_envstore_capture.kn:borrow stored in a captured local" \
    "negative_inner_envstore_escape.kn:borrow stored in a captured environment" \
    "negative_bucket_escape.kn:borrow cannot escape into bucket storage" \
    "negative_mut_write_shared.kn:cannot assign through an immutable reference" \
    "negative_aggregate_escape.kn:borrow passed to a call" \
    "negative_weak_heap.kn:borrow cannot escape into a heap allocation" \
    "negative_move_after_del.kn:use of moved local after del" \
    "negative_strict_any.kn:any/dynamic is not allowed in strict mode" \
    "negative_checked_any.kn:any/dynamic is not allowed in strict mode" \
    "negative_mutate_borrow.kn:cannot mutate a local while it is borrowed" \
    "negative_return.kn:escape:"; do
    file="${spec%%:*}"
    needle="${spec#*:}"
    path="$ROOT/tests/borrow/$file"
    if "$KN" check --strict "$path" >"$TMP/borrow-$file.log" 2>&1; then
        report FAIL "$file" "strict check accepted a negative borrow case"
    elif grep -Fq "$needle" "$TMP/borrow-$file.log"; then
        report PASS "$file" "diagnostic contains '$needle'"
    else
        report FAIL "$file" "missing '$needle': $(head -1 "$TMP/borrow-$file.log")"
    fi
done

if "$KN" check "$ROOT/tests/borrow/strict_attribute.kn" >"$TMP/borrow-attribute.log" 2>&1; then
    report FAIL "strict attribute" "@[strict] did not enable strict checking"
elif grep -Fq "cannot mutate a local while it is borrowed" "$TMP/borrow-attribute.log"; then
    report PASS "strict attribute" "@[strict] enables strict checking"
else
    report FAIL "strict attribute" "unexpected diagnostic: $(head -1 "$TMP/borrow-attribute.log")"
fi

if "$CR" "$ROOT/examples/01_hello.kn" >"$TMP/borrow-runtime.log" 2>&1; then
    report PASS "runtime regression" "non-strict execution remains available"
else
    report FAIL "runtime regression" "$(head -1 "$TMP/borrow-runtime.log")"
fi

echo "GATE RESULT: $pass passed, $fail failed, $hung hung"
[ "$fail" -eq 0 ]
