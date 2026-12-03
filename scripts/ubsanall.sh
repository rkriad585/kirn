#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BDIR="${KIRN_UBSAN_BUILD_DIR:-$ROOT/build-ubsan}"
RUNNER="${1:-$BDIR/kirnrun}"

if [ ! -f "$BDIR/CMakeCache.txt" ]; then
  cmake -S "$ROOT" -B "$BDIR" -DCMAKE_BUILD_TYPE=Debug -DKIRN_UBSAN=ON
fi
cmake --build "$BDIR" -j"$(nproc)"
[ -x "$RUNNER" ] || { echo "runner not found: $RUNNER" >&2; exit 1; }

fail=0
count=0
for f in "$ROOT"/examples/*.kn; do
  [ -e "$f" ] || continue
  count=$((count + 1))
  out="$(UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1" "$RUNNER" "$f" 2>&1 || true)"
  if printf '%s\n' "$out" | grep -Eq 'runtime error:|UndefinedBehaviorSanitizer'; then
    echo "UBSAN: $(basename "$f") ERROR"
    printf '%s\n' "$out" | tail -40
    fail=1
  fi
done

if [ "$fail" -ne 0 ]; then
  echo "UBSan failures detected"
  exit 1
fi
echo "UBSan corpus: ALL PASS ($count examples)"
