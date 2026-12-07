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
case "$output" in
    *"nesting too deep"*) ;;
    *)
    echo "FAIL frontend depth: missing bounded-nesting diagnostic" >&2
    printf '%s\n' "$output" >&2
    exit 1
    ;;
esac
echo "PASS frontend depth: bounded parser diagnostic"

python3 - "$TMP/large.kn" <<'PY'
import sys
path = sys.argv[1]
with open(path, "w", encoding="utf-8") as out:
    out.write("fn main() -> none { var xs = [")
    out.write(",".join("1" for _ in range(100000)))
    out.write("]; print(len(xs)); }\n")
PY

set +e
large_output="$($CHECKER check "$TMP/large.kn" 2>&1)"
large_rc=$?
set -e
case "$large_output" in
    *"macro expansion did not terminate"*)
    echo "FAIL frontend input size: macro-free large input hit expansion limit" >&2
    exit 1
    ;;
esac
if [ "$large_rc" -eq 139 ] || [ "$large_rc" -eq 134 ] || [ "$large_rc" -eq 11 ]; then
    echo "FAIL frontend input size: checker crashed (rc=$large_rc)" >&2
    exit 1
fi
echo "PASS frontend input size: macro-free 100000-element input"

cat > "$TMP/range.kn" <<'EOF'
fn main() -> none { print(9223372036854775808); }
EOF
set +e
range_output="$($CHECKER check "$TMP/range.kn" 2>&1)"
range_rc=$?
set -e
if [ "$range_rc" -eq 139 ] || [ "$range_rc" -eq 134 ] || [ "$range_rc" -eq 11 ]; then
    echo "FAIL integer literal range: checker crashed (rc=$range_rc)" >&2
    exit 1
fi
case "$range_output" in
    *"integer literal out of range for Int64"*) ;;
    *)
        echo "FAIL integer literal range: missing diagnostic" >&2
        printf '%s\n' "$range_output" >&2
        exit 1
        ;;
esac
echo "PASS integer literal range: oversized Int64 literal rejected"

cat > "$TMP/bigint_range.kn" <<'EOF'
fn main() -> none { print(BigInt("12abc")); }
EOF
set +e
bigint_output="$($ROOT/build/kirn run "$TMP/bigint_range.kn" 2>&1)"
bigint_rc=$?
set -e
if [ "$bigint_rc" -eq 139 ] || [ "$bigint_rc" -eq 134 ] || [ "$bigint_rc" -eq 11 ]; then
    echo "FAIL BigInt input: runtime crashed (rc=$bigint_rc)" >&2
    exit 1
fi
case "$bigint_output" in
    *"big_int() expects a signed decimal string"*) ;;
    *)
        echo "FAIL BigInt input: invalid suffix was accepted" >&2
        printf '%s\n' "$bigint_output" >&2
        exit 1
        ;;
esac
echo "PASS BigInt input: trailing garbage rejected"

cat > "$TMP/recursive.kn" <<'EOF'
fn recurse(n: Int) -> none { recurse(n + 1); }
fn main() -> none { recurse(0); }
EOF
set +e
recursive_output="$(timeout 10 "$ROOT/build/kirnrun" --no-vm "$TMP/recursive.kn" 2>&1)"
recursive_rc=$?
set -e
if [ "$recursive_rc" -eq 139 ] || [ "$recursive_rc" -eq 134 ] || [ "$recursive_rc" -eq 11 ] || [ "$recursive_rc" -eq 124 ]; then
    echo "FAIL runtime call depth: recursion crashed or timed out (rc=$recursive_rc)" >&2
    printf '%s\n' "$recursive_output" >&2
    exit 1
fi
case "$recursive_output" in
    *"call stack exhausted (maximum user call depth is 512)"*) ;;
    *)
        echo "FAIL runtime call depth: missing bounded diagnostic" >&2
        printf '%s\n' "$recursive_output" >&2
        exit 1
        ;;
esac
echo "PASS runtime call depth: recursive calls are bounded"

cat > "$TMP/float_cast.kn" <<'EOF'
fn main() -> none { print(Int(1e300)); }
EOF
set +e
cast_output="$(timeout 10 "$ROOT/build/kirnrun" --no-vm "$TMP/float_cast.kn" 2>&1)"
cast_rc=$?
set -e
if [ "$cast_rc" -eq 139 ] || [ "$cast_rc" -eq 134 ] || [ "$cast_rc" -eq 11 ] || [ "$cast_rc" -eq 124 ]; then
    echo "FAIL float cast range: crashed or timed out (rc=$cast_rc)" >&2
    printf '%s\n' "$cast_output" >&2
    exit 1
fi
case "$cast_output" in
    *"int: integer value out of range"*) ;;
    *)
        echo "FAIL float cast range: missing bounded diagnostic" >&2
        printf '%s\n' "$cast_output" >&2
        exit 1
        ;;
esac
echo "PASS float cast range: out-of-range conversion rejected"

cat > "$TMP/bigint_shift.kn" <<'EOF'
fn main() -> none { print(BigInt(1) << 16777217); }
EOF
set +e
shift_output="$(timeout 10 "$ROOT/build/kirnrun" --no-vm "$TMP/bigint_shift.kn" 2>&1)"
shift_rc=$?
set -e
if [ "$shift_rc" -eq 139 ] || [ "$shift_rc" -eq 134 ] || [ "$shift_rc" -eq 11 ] || [ "$shift_rc" -eq 124 ]; then
    echo "FAIL BigInt shift bound: crashed or timed out (rc=$shift_rc)" >&2
    printf '%s\n' "$shift_output" >&2
    exit 1
fi
case "$shift_output" in
    *"shift count exceeds 16777216 bits"*) ;;
    *)
        echo "FAIL BigInt shift bound: missing resource diagnostic" >&2
        printf '%s\n' "$shift_output" >&2
        exit 1
        ;;
esac
echo "PASS BigInt shift bound: excessive allocation rejected"

cat > "$TMP/char_scalar.kn" <<'EOF'
fn main() -> none { print(Char(55296)); }
EOF
set +e
char_output="$(timeout 10 "$ROOT/build/kirnrun" --no-vm "$TMP/char_scalar.kn" 2>&1)"
char_rc=$?
set -e
if [ "$char_rc" -eq 139 ] || [ "$char_rc" -eq 134 ] || [ "$char_rc" -eq 11 ] || [ "$char_rc" -eq 124 ]; then
    echo "FAIL Unicode scalar boundary: crashed or timed out (rc=$char_rc)" >&2
    printf '%s\n' "$char_output" >&2
    exit 1
fi
case "$char_output" in
    *"Char(): expected a Unicode scalar or non-empty string"*) ;;
    *)
        echo "FAIL Unicode scalar boundary: surrogate was accepted" >&2
        printf '%s\n' "$char_output" >&2
        exit 1
        ;;
esac
echo "PASS Unicode scalar boundary: surrogate rejected"
