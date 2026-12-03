#!/usr/bin/env bash
# Phase 10 release contract: static-link command generation plus installer
# archive and checksum production.
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/_common.sh"

echo "=== gate 10: release artifacts ==="
out="$TMP/release"
mkdir -p "$out"
if ! "$KIRN" build --install --result "$out" -o "$TMP/kirn-gate" \
        "$ROOT/examples/01_hello.kn" >"$TMP/build.log" 2>&1; then
    cat "$TMP/build.log"
    report FAIL "kirn build --install"
    exit 1
fi
archive="$out/kirn-gate-linux-amd64.tar.gz"
if [ ! -f "$archive" ] || [ ! -f "$out/SHA256SUMS" ]; then
    report FAIL "release files" "missing archive or SHA256SUMS"
    exit 1
fi
if ! (cd "$out" && sha256sum --check SHA256SUMS >/dev/null); then
    report FAIL "SHA256SUMS verification"
    exit 1
fi
if ! tar -tzf "$archive" | grep -qx 'kirn-gate'; then
    report FAIL "archive contents" "kirn-gate missing"
    exit 1
fi
dry="$TMP/static.log"
if ! "$KIRN" build --static -### "$ROOT/examples/01_hello.kn" >"$dry" 2>&1 ||
   ! grep -Eq '(^|[[:space:]])-static([[:space:]]|$)' "$dry"; then
    cat "$dry"
    report FAIL "static link command"
    exit 1
fi
report PASS "static link command"

# A failed child compiler must never wrap std::system's POSIX wait status to
# shell exit 0. On hosts without static OpenSSL/zlib/SQLite archives, this
# intentionally fails at the linker; the driver must still report nonzero.
static_out="$TMP/static-build.out"
set +e
"$KIRN" build --release --static "$ROOT/examples/01_hello.kn" \
    -o "$TMP/static-kirn" >"$static_out" 2>&1
static_rc=$?
set -e
if grep -Eq 'cannot find -l(crypto|z|sqlite3)' "$static_out" && [ "$static_rc" -eq 0 ]; then
    report FAIL "static compiler failure status" "linker failed but kirn returned 0"
    exit 1
fi
report PASS "static compiler failure status" "exit=$static_rc"
echo "GATE RESULT: 2 passed, 0 failed, 0 hung"
