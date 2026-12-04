#!/usr/bin/env bash
# Standalone gate script. Every gate in this directory runs on its own:
#     bash scripts/gates/6_test.sh
# There is no aggregate driver - loading the shared setup (ROOT, binaries,
# report(), TMP) is done here unconditionally.
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/_common.sh"
GATE_START=${GATE_START:-$(date +%s)}
GATE_FILES=0

echo "=== gate 6: test (stdlib/pat via kirn driver) ==="
rm -f "$ROOT/.io_tmp_test.txt"   # io_test.kn uses append-only scratch; no unlink primitive
if [ "${KIRN_CTEST:-0}" = 1 ]; then
    # CTest runs this gate after the large example corpus. Keep each test in a
    # fresh driver process so native socket descriptors and other process-wide
    # runtime state cannot leak between otherwise independent test files.
    out6=""
    c6=0
    for test_file in "$ROOT"/stdlib/pat/*_test.kn; do
        test_name="$(basename "$test_file")"
        if [ "${KIRN_RESTRICTED_NETWORK:-0}" = 1 ] && {
            [ "$test_name" = "async_test.kn" ] || [ "$test_name" = "socket_test.kn" ] ||
            [ "$test_name" = "socket_wrapper_test.kn" ] || [ "$test_name" = "http_network_test.kn" ];
        }; then
            out6+="SKIP $test_name: CTest sandbox disallows localhost sockets\n"
            continue
        fi
        one=$(cd "$ROOT" && timeout "$WATCH" "$KIRN" test "$test_file" 2>&1)
        one_rc=$?
        out6+="$one\n"
        if [ "$one_rc" -ne 0 ] || ! echo "$one" | grep -q "1 passed, 0 failed"; then
            c6=1
        fi
    done
else
    out6=$(cd "$ROOT" && timeout "$WATCH" "$KIRN" test stdlib/pat 2>&1); c6=$?
fi
rm -f "$ROOT/.io_tmp_test.txt"
expected_tests=$(find "$ROOT/stdlib/pat" -maxdepth 1 -name '*_test.kn' -type f | wc -l)
if [ "${KIRN_CTEST:-0}" = 1 ]; then
    if [ "${KIRN_RESTRICTED_NETWORK:-0}" = 1 ]; then
        expected_tests=$((expected_tests - 4))
    fi
    passed_tests=$(printf '%s\n' "$out6" | grep -c "1 passed, 0 failed" || true)
    if [ "$c6" = 0 ] && [ "$passed_tests" = "$expected_tests" ]; then
        report PASS "kirn test stdlib/pat (isolated)" "$passed_tests tests"
    else
        printf '%s\n' "$out6"
        report FAIL "kirn test stdlib/pat (isolated)" "$passed_tests/$expected_tests passed"
    fi
elif [ "$c6" = 0 ] && echo "$out6" | grep -q "$expected_tests passed, 0 failed"; then
    report PASS "kirn test stdlib/pat" "$(echo "$out6" | grep -c 'PASS') tests"
else
    printf '%s\n' "$out6"
    report FAIL "kirn test stdlib/pat" "rc=$c6: $(echo "$out6" | tail -1)"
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
