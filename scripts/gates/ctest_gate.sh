#!/usr/bin/env bash
# CTest adapter for corpus gates. A long corpus run can transiently lose an
# ephemeral localhost socket while the kernel reclaims descriptors. Retry only
# that known network-shaped failure; all other failures remain immediate.
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
gate="${1:?gate name required}"
log="$(mktemp "${TMPDIR:-/tmp}/kirn-ctest-gate.XXXXXX")"
trap 'rm -f "$log"' EXIT

run_gate() {
    KIRN_BUILD_DIR="${KIRN_BUILD_DIR:-$ROOT/build}" \
        bash "$ROOT/scripts/gates/$gate" 2>&1 | tee "$log"
    return "${PIPESTATUS[0]}"
}

run_gate
rc=$?
if [ "$rc" -ne 0 ] && rg -q 'panic: (tcp|udp)_bind: bind failed|panic: (tcp|udp)_bind: bind:' "$log"; then
    echo "CTEST RETRY: transient localhost bind failure in $gate"
    run_gate
    rc=$?
fi
exit "$rc"
