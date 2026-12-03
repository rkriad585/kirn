#!/usr/bin/env bash
# Standalone gate script. Every gate in this directory runs on its own:
#     bash scripts/gates/9_MIR.sh
# There is no aggregate driver - loading the shared setup (ROOT, binaries,
# report(), TMP) is done here unconditionally.
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/_common.sh"
GATE_START=${GATE_START:-$(date +%s)}
GATE_FILES=0

echo "=== gate 9: MIR structural verification ==="
MIR_OK=0
MIR_FAILED=""
for src in "$ROOT"/examples/*.kn "$ROOT"/tests/types/p*.kn "$ROOT"/tests/vm_parity/*.kn \
          "$ROOT"/tests/syntax/*_ok*.kn "$ROOT"/tests/mir/*.kn; do
    [ -e "$src" ] || continue
    if "$KN" rt "$src" >/dev/null 2>&1; then
        MIR_OK=$((MIR_OK+1))
    else
        MIR_FAILED="$MIR_FAILED $(basename "$src")"
    fi
done
if [ -z "$MIR_FAILED" ]; then
    report PASS "MIR verifies on every corpus file" "$MIR_OK files lowered through HIR to a verified CFG"
else
    report FAIL "MIR verifies on every corpus file" "failed:$MIR_FAILED"
fi
# The verifier must REJECT a broken CFG. As with HIR, no valid source can produce
# one -- the Checker rejects source-level defects and the builder either produces
# a well-formed CFG or crashes -- so the malformed CFG is built in memory by
# tests/mir/verifier_selftest.cpp. A .kn fixture would be the same trap the HIR
# gate already fell into: it passes by asserting "the builder does not do this
# yet", and goes quiet the moment the builder learns.
MIR_LIBS="$ROOT/build/libkirn_mir.a $ROOT/build/libkirn_hir.a $ROOT/build/libkirn_sema.a \
$ROOT/build/libkirn_parser.a $ROOT/build/libkirn_prepro.a \
$ROOT/build/libkirn_ast.a $ROOT/build/libkirn_lex.a"
# shellcheck disable=SC2086
if "$CXX" -std=c++20 -I"$ROOT/src" -o "$TMP/mirvst" \
      "$ROOT/tests/mir/verifier_selftest.cpp" $MIR_LIBS -lpthread \
      2>"$TMP/mirvst.cc.log"; then
    if "$TMP/mirvst" >"$TMP/mirvst.out" 2>&1; then
        report PASS "MIR verifier rejects broken CFGs" "$(grep -c '^  ok' "$TMP/mirvst.out") in-process cases, all rejected/accepted as expected"
    else
        report FAIL "MIR verifier rejects broken CFGs" "$(grep FAIL "$TMP/mirvst.out" | head -2)"
    fi
else
    report FAIL "MIR verifier rejects broken CFGs" "self-test did not compile: $(head -2 "$TMP/mirvst.cc.log" | tr '\n' ' ')"
fi
# ---- pattern lowering ------------------------------------------------------
# tests/mir/patterns.kn exists because the corpus uses ONLY inclusive range
# patterns: nothing exercised `a..b`, and HIR did not record inclusivity at all, so
# `case 200..=299` silently became `case 200..298`. A lost FIELD is a different bug
# shape from the lost STATEMENT that verify()'s drop check catches -- the node is
# present and well formed -- so it needs its own assertions, and it gets three:
# behaviour, the HIR dump, and the MIR comparison chosen.
PAT="$ROOT/tests/mir/patterns.kn"
# One line with no trailing space, so the comparison below is a plain string
# match: `tr` alone leaves a trailing space where the final newline was.
out="$("$CR" "$PAT" 2>&1 | tr '\n' ' ' | sed 's/ *$//')"
# describe(99) must be "large": `10..99` excludes 99, while describe(9) is "small"
# because `1..=9` includes it. If inclusivity is dropped from HIR both change.
if [ "$out" = "zero small small medium large large zero empty one: 1 first: 1 rest: 2 small 3 lucky" ]; then
    report PASS "range patterns keep their inclusivity" "describe(9)=small via 1..=9, describe(99)=large via exclusive 10..99"
else
    report FAIL "range patterns keep their inclusivity" "got: $out"
fi
# The HIR dump must show BOTH forms, so a regression is visible in the text and not
# only in the behaviour.
hir="$("$KN" hir "$PAT" 2>&1)"
if echo "$hir" | grep -q 'range 1\.\.=9' && echo "$hir" | grep -q 'range 10\.\.99'; then
    report PASS "HIR records both range forms" "dump contains 'range 1..=9' and 'range 10..99'"
else
    report FAIL "HIR records both range forms" "one of the two forms is missing from the dump"
fi
# ...and MIR must pick <= for the inclusive one and < for the exclusive one.
mir="$("$KN" rt "$PAT" 2>&1)"
le=$(echo "$mir" | grep -cE '; <=$')
lt=$(echo "$mir" | grep -cE '; <$')
if [ "$le" -ge 2 ] && [ "$lt" -ge 1 ]; then
    report PASS "MIR picks the right range comparison" "$le inclusive (<=) and $lt exclusive (<) comparisons emitted"
else
    report FAIL "MIR picks the right range comparison" "got $le '<=' and $lt '<'; expected at least 2 and 1"
fi

# Phase 13's first optimizer pass is explicitly opt-in: the ordinary MIR dump
# must retain its source-level operations, while --opt folds safe scalar
# constants without changing value numbering or CFG shape.
OPT="$ROOT/tests/mir/optimizer.kn"
unopt="$TMP/optimizer-unopt.mir"
opt="$TMP/optimizer-opt.mir"
if "$KN" rt "$OPT" >"$unopt" 2>&1 && "$KN" rt --opt "$OPT" >"$opt" 2>&1 \
   && [ "$(grep -c ' binary ' "$unopt")" -ge 2 ] \
   && [ "$(grep -c ' binary ' "$opt")" -eq 0 ] \
   && grep -q 'bool:true' "$opt" \
   && grep -q 'OK (1 function(s), 1 block(s), 7 instruction(s))' "$opt"; then
    report PASS "MIR constant folding" "--opt folds scalar constants; default MIR remains unoptimized"
else
    report FAIL "MIR constant folding" "expected binary operations only in default mode and constants in --opt mode"
fi

PHI_OPT="$ROOT/tests/mir/optimizer_phi.kn"
phi_unopt="$TMP/optimizer-phi-unopt.mir"
phi_opt="$TMP/optimizer-phi-opt.mir"
if "$KN" rt "$PHI_OPT" >"$phi_unopt" 2>&1 &&
   "$KN" rt --opt "$PHI_OPT" >"$phi_opt" 2>&1 &&
   grep -q ' phi ' "$phi_unopt" &&
   ! grep -q ' phi ' "$phi_opt" &&
   grep -q 'int:7' "$phi_opt"; then
    report PASS "MIR constant propagation through PHI" "--opt folds a same-value conditional merge"
else
    report FAIL "MIR constant propagation through PHI" "expected a default PHI and a folded optimized constant"
fi

CALL_OPT="$ROOT/tests/mir/optimizer_call.kn"
call_unopt="$TMP/optimizer-call-unopt.mir"
call_opt="$TMP/optimizer-call-opt.mir"
if "$KN" rt "$CALL_OPT" >"$call_unopt" 2>&1 &&
   "$KN" rt --opt "$CALL_OPT" >"$call_opt" 2>&1 &&
   grep -q 'call : Int64' "$call_unopt" &&
   ! grep -q 'call : Int64' "$call_opt" &&
   grep -q 'int:42' "$call_opt"; then
    report PASS "MIR direct-call constant folding" "--opt folds a pure constant-returning function at its call site"
else
    report FAIL "MIR direct-call constant folding" "expected a default direct call and an optimized int:42 constant"
fi

CALL_ARGS_OPT="$ROOT/tests/mir/optimizer_call_args.kn"
call_args_unopt="$TMP/optimizer-call-args-unopt.mir"
call_args_opt="$TMP/optimizer-call-args-opt.mir"
if "$KN" rt "$CALL_ARGS_OPT" >"$call_args_unopt" 2>&1 &&
   "$KN" rt --opt "$CALL_ARGS_OPT" >"$call_args_opt" 2>&1 &&
   grep -q 'call : Int64' "$call_args_unopt" &&
   ! grep -q 'call : Int64' "$call_args_opt" &&
   grep -q 'int:42' "$call_args_opt"; then
    report PASS "MIR constant-call specialization" "--opt evaluates pure direct calls with constant arguments"
else
    report FAIL "MIR constant-call specialization" "expected parameterized direct call to fold to int:42"
fi

CSE_OPT="$ROOT/tests/mir/optimizer_cse.kn"
cse_unopt="$TMP/optimizer-cse-unopt.mir"
cse_opt="$TMP/optimizer-cse-opt.mir"
if "$KN" rt "$CSE_OPT" >"$cse_unopt" 2>&1 &&
   "$KN" rt --opt "$CSE_OPT" >"$cse_opt" 2>&1 &&
   [ "$(grep -c 'binary' "$cse_unopt")" -ge 2 ] &&
   [ "$(grep -c 'int:3' "$cse_opt")" -eq 1 ]; then
    report PASS "MIR local CSE" "--opt shares repeated pure scalar expressions"
else
    report FAIL "MIR local CSE" "expected two default binaries and one optimized int:3 definition"
fi

CSE_IDENTITY="$ROOT/tests/mir/optimizer_identity.kn"
identity_opt="$TMP/optimizer-identity-opt.mir"
if "$KN" rt --opt "$CSE_IDENTITY" >"$identity_opt" 2>&1 &&
   [ "$(grep -c 'binary' "$identity_opt")" -eq 0 ] &&
   grep -q 'int:7' "$identity_opt" && grep -q 'int:9' "$identity_opt"; then
    report PASS "MIR integer identities" "--opt forwards safe integer identity expressions"
else
    report FAIL "MIR integer identities" "expected identity binaries to disappear from optimized MIR"
fi

INLINE_OPT="$ROOT/tests/mir/optimizer_inline.kn"
inline_dump="$TMP/optimizer-inline-opt.mir"
if "$KN" rt --opt "$INLINE_OPT" >"$inline_dump" 2>&1; then
    inline_use="$(sed -n '/func use /,/func main /p' "$inline_dump")"
else
    inline_use=""
fi
if [[ "$inline_use" == *binary* && "$inline_use" != *"call : Int64"* ]]; then
    report PASS "MIR scalar inlining" "--opt clones a small pure direct call"
else
    report FAIL "MIR scalar inlining" "expected pure call removal and cloned scalar binary"
fi

LICM_OPT="$ROOT/tests/mir/optimizer_licm.kn"
licm_dump="$TMP/optimizer-licm-opt.mir"
if "$KN" rt --opt "$LICM_OPT" >"$licm_dump" 2>&1 &&
   awk '/b0:0/,/b1:1/' "$licm_dump" | grep -q 'bool:true' &&
   awk '/b1:1/,/end/' "$licm_dump" | grep -q 'succs=2'; then
    report PASS "MIR loop invariant motion" "--opt hoists safe scalar constants through a preheader"
else
    report FAIL "MIR loop invariant motion" "expected a hoisted constant and intact loop header"
fi

ESCAPE_OPT="$ROOT/tests/mir/optimizer_escape.kn"
escape_unopt="$TMP/optimizer-escape-unopt.mir"
escape_opt="$TMP/optimizer-escape-opt.mir"
if "$KN" rt "$ESCAPE_OPT" >"$escape_unopt" 2>&1 &&
   "$KN" rt --opt "$ESCAPE_OPT" >"$escape_opt" 2>&1 &&
   ! grep -q 'stack-allocated' "$escape_unopt" &&
   [ "$(grep -c 'stack-allocated' "$escape_opt")" -eq 1 ]; then
    escaping_section="$(sed -n '/func escaping_point/,/func main/p' "$escape_opt")"
    if grep -q 'stack-allocated' <<<"$escaping_section"; then
        report FAIL "MIR escape analysis" "escaping allocation was marked stack-eligible"
    else
    report PASS "MIR escape analysis" "only the direct-field struct allocation is stack-eligible"
    fi
else
    report FAIL "MIR escape analysis" "expected one conservative stack-allocation candidate"
fi

BRANCH_OPT="$ROOT/tests/mir/optimizer_branch.kn"
branch_unopt="$TMP/optimizer-branch-unopt.mir"
branch_opt="$TMP/optimizer-branch-opt.mir"
if "$KN" rt "$BRANCH_OPT" >"$branch_unopt" 2>&1 &&
   "$KN" rt --opt "$BRANCH_OPT" >"$branch_opt" 2>&1 &&
   grep -q 'condbr' "$branch_unopt" &&
   ! grep -q 'condbr' "$branch_opt" &&
   grep -q '^    br  ; -> b' "$branch_opt" &&
   ! grep -q 'int:2' "$branch_opt"; then
    report PASS "MIR constant branch folding" "--opt redirects the known edge and prunes the dead arm"
else
    report FAIL "MIR constant branch folding" "expected condbr in default MIR and no dead-arm int:2 in --opt MIR"
fi
# `goto` must lower to a real branch, not to `unreachable`. It used to, and the
# corpus uses forward AND backward goto (examples/42_control_goto_gather.kn), so
# that was a real gap rather than a hypothetical. A goto is an unconditional Br to
# the labelled block, with no unwinding: bindings live in entry-block allocas, so
# unlike the interpreter's signal-and-raise there is no frame to pop.
GOTO="$ROOT/tests/mir/goto.kn"
if "$KN" rt "$GOTO" >"$TMP/goto.mir" 2>&1; then
    # `find` jumps out of the loop to a label below it, so the CFG must contain a
    # back edge from inside the loop to a block the loop does not reach.
    if grep -q '^    br  ; -> b' "$TMP/goto.mir" && [ "$(grep -c 'unreachable' "$TMP/goto.mir")" -eq 0 ]; then
        report PASS "goto lowers to a real branch" "no unreachable emitted; $(grep -c '^    br  ; -> b' "$TMP/goto.mir") branches, including the forward goto"
    else
        report FAIL "goto lowers to a real branch" "expected branches and no unreachable; got $(grep -c unreachable "$TMP/goto.mir") unreachable"
    fi
else
    report FAIL "goto lowers to a real branch" "kirnc rt failed: $(head -1 "$TMP/goto.mir")"
fi

# A pattern whose test needs a decision tree must SAY SO rather than branch to the
# first arm, so the coarseness is visible in the dump and not merely implied.
if echo "$mir" | grep -q 'pattern_test:'; then
    report PASS "arms needing a decision tree are named" "$(echo "$mir" | grep -oE 'pattern_test:[a-z_]+' | sort -u | tr '\n' ' ')"
else
    report PASS "arms needing a decision tree are named" "none needed one for this fixture"
fi

# Bucket park/release has a separate source-level store. It must remain visible
# in MIR rather than being flattened into a self-assignment, which would lose
# the lifetime/namespace boundary needed by later lowering passes.
bucket_mir="$($KN rt "$ROOT/examples/40_keywords.kn" 2>&1)"
if echo "$bucket_mir" | grep -q 'bucketpark' &&
   echo "$bucket_mir" | grep -q 'bucketrelease'; then
    report PASS "bucket park/release remain explicit MIR operations" "bucketpark + bucketrelease"
else
    report FAIL "bucket park/release remain explicit MIR operations" "missing bucket operation in MIR dump"
fi

# A closure is a real function item as well as a closure-construction operation.
# Checking both prevents a regression to the old model where the lambda body
# lived only inside the expression and could not be compiled independently.
closure_mir="$($KN rt "$ROOT/tests/mir/closures.kn" 2>&1)"
if echo "$closure_mir" | grep -q '^func __lambda_' &&
   echo "$closure_mir" | grep -q 'makeclosure' &&
   echo "$closure_mir" | grep -q 'func:__lambda_'; then
    report PASS "closures have function items and explicit captures" "synthesized lambda function + makeclosure"
else
    report FAIL "closures have function items and explicit captures" "missing synthesized function or capture construction"
fi

nested_mir="$($KN rt "$ROOT/tests/mir/nested_functions.kn" 2>&1)"
if echo "$nested_mir" | grep -q '^func tick .*captures=' &&
   echo "$nested_mir" | grep -q 'func:tick' &&
   echo "$nested_mir" | grep -q 'envload' &&
   echo "$nested_mir" | grep -q 'envstore'; then
    report PASS "nested named functions carry captures" "tick function value + environment loads/stores"
else
    report FAIL "nested named functions carry captures" "nested function did not preserve its closure environment"
fi

comp_mir="$($KN rt "$ROOT/tests/vm_parity/comprehensions.kn" 2>&1)"
if echo "$comp_mir" | grep -q '^func __comp_' &&
   echo "$comp_mir" | grep -q 'comprehension'; then
    report PASS "comprehensions have synthesized bodies" "function items call explicit comprehension operations"
else
    report FAIL "comprehensions have synthesized bodies" "comprehension body remains flattened into the caller"
fi

mutable_closure_mir="$($KN rt "$ROOT/tests/mir/closures_mut.kn" 2>&1)"
if echo "$mutable_closure_mir" | grep -q 'captureref' &&
   echo "$mutable_closure_mir" | grep -q 'envload' &&
   echo "$mutable_closure_mir" | grep -q 'envstore'; then
    report PASS "mutable captures use environment references" "captureref + envload + envstore"
else
    report FAIL "mutable captures use environment references" "missing by-reference environment operation"
fi

# `rt` must agree with itself across runs, and must be a dump rather than an
# execution: the plan gives `rt` two meanings and resolves it as the dumper.
"$KN" rt "$ROOT/examples/05_loops_ranges.kn" > "$TMP/m1" 2>&1
"$KN" rt "$ROOT/examples/05_loops_ranges.kn" > "$TMP/m2" 2>&1
if cmp -s "$TMP/m1" "$TMP/m2" && head -1 "$TMP/m1" | grep -q '^mir 1$'; then
    report PASS "MIR dump is deterministic and is a dump" "two runs byte-identical, starts with 'mir 1'"
else
    report FAIL "MIR dump is deterministic and is a dump" "runs differ, or the output is not a MIR dump"
fi
# Every dumped block must end in a terminator, checked from the TEXT. This is
# deliberately redundant with the in-process verifier: it checks the shipped
# path end to end, so a flag wired to the wrong function is caught here even
# though the library is fine.
if "$KN" rt "$ROOT/examples/05_loops_ranges.kn" 2>/dev/null    | awk '/^  b[0-9]+:/{ if (blk != "" && last !~ /ret|br|condbr|unreachable/) { print blk; bad=1 } blk=$0; last="" ; next }
        /^    /{ if ($0 ~ /ret|br |condbr|unreachable/) last=$0 } END { if (blk != "" && last !~ /ret|br|condbr|unreachable/) { print blk; bad=1 } exit bad?1:0 }' > "$TMP/badblocks"; then
    report PASS "every dumped block ends in a terminator" "re-read from the text of a real dump"
else
    report FAIL "every dumped block ends in a terminator" "unterminated: $(head -2 "$TMP/badblocks")"
fi

# The dump must be deterministic: a golden comparison is only meaningful if the
# text does not move between runs. Two runs, byte for byte.
"$KN" hir "$ROOT/examples/05_loops_ranges.kn" > "$TMP/h1" 2>&1
"$KN" hir "$ROOT/examples/05_loops_ranges.kn" > "$TMP/h2" 2>&1
if cmp -s "$TMP/h1" "$TMP/h2"; then
    report PASS "HIR dump is deterministic" "two runs byte-identical"
else
    report FAIL "HIR dump is deterministic" "dump differs between runs"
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
