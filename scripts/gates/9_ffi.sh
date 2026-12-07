#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
RUNNER="$ROOT/build/kirn"
cd "$ROOT"

NATIVE_TMP="$(mktemp -d "${TMPDIR:-/tmp}/kirn-ffi-native.XXXXXX")"
trap 'rm -rf "$NATIVE_TMP"' EXIT

if [[ ! -x "$RUNNER" ]]; then
  echo "FAIL ffi: build/kirn is missing; build the project first" >&2
  exit 1
fi

echo "=== gate 9: cross-language FFI matrix ==="
"$RUNNER" ffi --doctor

bindgen_output="$($RUNNER bindgen examples/x-ffi/bindgen.h)"
for expected in \
  'use import c:bindgen;' \
  'extern fn kirn_bindgen_add(a: i64, b: i64) -> i64;' \
  'extern fn kirn_bindgen_greet(who: *Char) -> *Char;' \
  'extern fn kirn_bindgen_ping() -> none;'; do
  if ! printf '%s\n' "$bindgen_output" | grep -Fq "$expected"; then
    echo "FAIL  bindgen: missing '$expected'" >&2
    printf '%s\n' "$bindgen_output" >&2
    exit 1
  fi
done
printf 'PASS  %-20s %s\n' 'bindgen' 'scalar/pointer declarations'

fixtures=(
  'c_basic.kn|42'
  'c_array.kn|[2, 3, 4]'
  'cpp_basic.kn|42'
  'rust_basic.kn|42'
  'go_basic.kn|42'
  'python_basic.kn|42'
  'ruby_basic.kn|42'
  'callback.kn|22'
  'packed.kn|42'
  'go_embed.kn|42'
)

for item in "${fixtures[@]}"; do
  IFS='|' read -r fixture expected <<< "$item"
  if command -v timeout >/dev/null 2>&1; then
    output="$(timeout 60s "$RUNNER" run "examples/x-ffi/$fixture" 2>&1)"
  else
    output="$("$RUNNER" run "examples/x-ffi/$fixture" 2>&1)"
  fi
  printf 'PASS  %-20s %s\n' "$fixture" "$(printf '%s\n' "$output" | tail -1)"
  if ! printf '%s\n' "$output" | grep -Fq -- "$expected"; then
    echo "FAIL  $fixture: expected '$expected'" >&2
    printf '%s\n' "$output" >&2
    exit 1
  fi
done

for fixture in c_bytes.kn c_handle.kn; do
  output="$($RUNNER run "examples/x-ffi/$fixture" 2>&1)" || {
    echo "FAIL  $fixture: $(printf '%s\n' "$output" | head -1)" >&2
    printf '%s\n' "$output" >&2
    exit 1
  }
  printf 'PASS  %-20s %s\n' "$fixture" 'byte-buffer/opaque-handle round-trip'
done

collision_output="$($RUNNER run examples/x-ffi/go_embed_collision.kn 2>&1 || true)"
if ! printf '%s\n' "$collision_output" | grep -Fq 'KIRN-FFI-E0410'; then
  echo "FAIL  go_embed_collision.kn: expected KIRN-FFI-E0410" >&2
  printf '%s\n' "$collision_output" >&2
  exit 1
fi
printf 'PASS  %-20s %s\n' 'go embed collision' 'KIRN-FFI-E0410'

callback_output="$($RUNNER run examples/x-ffi/callback_missing_attr.kn 2>&1 || true)"
if ! printf '%s\n' "$callback_output" | grep -Fq 'KIRN-FFI-E0411'; then
  echo "FAIL  callback_missing_attr.kn: expected KIRN-FFI-E0411" >&2
  printf '%s\n' "$callback_output" >&2
  exit 1
fi
printf 'PASS  %-20s %s\n' 'callback attribute' 'KIRN-FFI-E0411'

ruby_error_output="$($RUNNER run examples/x-ffi/ruby_error_case.kn 2>&1 || true)"
if ! printf '%s\n' "$ruby_error_output" | grep -Fq 'KIRN-FFI-E0605'; then
  echo "FAIL  ruby_error_case.kn: expected KIRN-FFI-E0605" >&2
  printf '%s\n' "$ruby_error_output" >&2
  exit 1
fi
printf 'PASS  %-20s %s\n' 'ruby exception' 'KIRN-FFI-E0605'

discovery_output="$($RUNNER run examples/x-ffi/discovery_mismatch_case.kn 2>&1 || true)"
if ! printf '%s\n' "$discovery_output" | grep -Fq 'KIRN-FFI-E0701'; then
  echo "FAIL  discovery_mismatch_case.kn: expected KIRN-FFI-E0701" >&2
  printf '%s\n' "$discovery_output" >&2
  exit 1
fi
printf 'PASS  %-20s %s\n' 'symbol discovery' 'KIRN-FFI-E0701'

go_benchmark="$($RUNNER run examples/x-ffi/go_bench.kn)"
if ! printf '%s\n' "$go_benchmark" | grep -Eq '^[0-9]+(\.[0-9]+)?$'; then
  echo "FAIL  go_bench.kn: expected numeric per-call measurement" >&2
  printf '%s\n' "$go_benchmark" >&2
  exit 1
fi
printf 'PASS  %-20s %s ns/call\n' 'go_bench.kn' "$go_benchmark"

benchmark=$("$RUNNER" bench examples/x-ffi/bench_add.kn 2)
printf 'PASS  %-20s %s\n' 'bench_add.kn' "$benchmark"
grep -Fq 'bench examples/x-ffi/bench_add.kn runs=2' <<< "$benchmark"
matrix=$($RUNNER run examples/x-ffi/bench_matrix.kn)
printf 'PASS  %-20s %s\n' 'bench_matrix.kn' "$matrix"
for language in c cpp rust go python ruby; do
  grep -Fq "'$language':" <<< "$matrix"
done

native_output="$NATIVE_TMP/c_basic"
KIRN_NO_CACHE=1 "$RUNNER" build --native examples/x-ffi/c_basic.kn \
  -o "$native_output" >/dev/null
native_result="$($native_output 2>&1)"
if ! grep -Fq '42' <<< "$native_result"; then
  echo "FAIL  native c_basic: expected 42, got '$native_result'" >&2
  exit 1
fi
printf 'PASS  %-20s %s\n' 'native c_basic.kn' "$native_result"

linked_output="$NATIVE_TMP/native_linked"
KIRN_NO_CACHE=1 "$RUNNER" build --release --native \
  examples/x-ffi/native_linked.kn -o "$linked_output" >/dev/null
linked_result="$($linked_output 2>&1)"
if ! grep -Fq '42' <<< "$linked_result"; then
  echo "FAIL  native linked FFI: expected 42, got '$linked_result'" >&2
  exit 1
fi
printf 'PASS  %-20s %s\n' 'native linked FFI' "$linked_result"

linked_cpp_output="$NATIVE_TMP/native_linked_cpp"
KIRN_NO_CACHE=1 "$RUNNER" build --release --native \
  examples/x-ffi/native_linked_cpp.kn -o "$linked_cpp_output" >/dev/null
linked_cpp_result="$($linked_cpp_output 2>&1)"
if ! grep -Fq '42' <<< "$linked_cpp_result"; then
  echo "FAIL  native linked C++ FFI: expected 42, got '$linked_cpp_result'" >&2
  exit 1
fi
printf 'PASS  %-20s %s\n' 'native linked C++' "$linked_cpp_result"

linked_rust_output="$NATIVE_TMP/native_linked_rust"
KIRN_NO_CACHE=1 "$RUNNER" build --release --native \
  examples/x-ffi/native_linked_rust.kn -o "$linked_rust_output" >/dev/null
linked_rust_result="$($linked_rust_output 2>&1)"
if ! grep -Fq '42' <<< "$linked_rust_result"; then
  echo "FAIL  native linked Rust FFI: expected 42, got '$linked_rust_result'" >&2
  exit 1
fi
printf 'PASS  %-20s %s\n' 'native linked Rust' "$linked_rust_result"

linked_go_output="$NATIVE_TMP/native_linked_go"
KIRN_NO_CACHE=1 "$RUNNER" build --release --native \
  examples/x-ffi/native_linked_go.kn -o "$linked_go_output" >/dev/null
linked_go_result="$($linked_go_output 2>&1)"
if ! grep -Fq '42' <<< "$linked_go_result"; then
  echo "FAIL  native linked Go FFI: expected 42, got '$linked_go_result'" >&2
  exit 1
fi
printf 'PASS  %-20s %s\n' 'native linked Go' "$linked_go_result"

echo "GATE RESULT: FFI fixtures plus benchmark passed"
