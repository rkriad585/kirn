#!/usr/bin/env bash
# Build and run small reference bindings for the Phase 15 FFI comparison.
# The harness is intentionally host-only: it reports the reference boundary
# costs and never changes the Kirn build or its generated cache.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/kirn-ffi-reference.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT
ITERATIONS="${1:-100000}"

cat >"$TMP/add.c" <<'EOF'
#include <stdint.h>
int64_t kirn_reference_add(int64_t a, int64_t b) { return a + b; }
EOF

echo "reference iterations=$ITERATIONS"

cc_ref="${CC:-cc}"
if command -v "$cc_ref" >/dev/null 2>&1; then
  cat >"$TMP/c_ref.c" <<'EOF'
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
int64_t kirn_reference_add(int64_t, int64_t);
static uint64_t nanos(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
int main(int argc, char **argv) {
    uint64_t n = argc > 1 ? (uint64_t)strtoull(argv[1], 0, 10) : 100000;
    int64_t result = 0;
    uint64_t start = nanos();
    for (uint64_t i = 0; i < n; ++i) result = kirn_reference_add(20, 22);
    double ns = (double)(nanos() - start) / (double)n;
    printf("c_direct_ns=%.3f result=%lld\n", ns, (long long)result);
    return result == 42 ? 0 : 1;
}
EOF
  "$cc_ref" -O2 -std=c11 -D_POSIX_C_SOURCE=200809L \
    "$TMP/c_ref.c" "$TMP/add.c" -o "$TMP/c_ref"
  "$TMP/c_ref" "$ITERATIONS"
else
  echo "SKIP c_direct_ns (C compiler unavailable)"
fi

if command -v go >/dev/null 2>&1 && command -v "$cc_ref" >/dev/null 2>&1; then
  cat >"$TMP/go.mod" <<'EOF'
module kirn-reference

go 1.20
EOF
  cat >"$TMP/go_export.go" <<'EOF'
package main
/*
#include <stdint.h>
*/
import "C"
//export kirn_go_reference_add
func kirn_go_reference_add(a C.longlong, b C.longlong) C.longlong { return a + b }
func main() {}
EOF
  (cd "$TMP" && CGO_ENABLED=1 go build -buildmode=c-shared -o "$TMP/libgo_ref.so" "$TMP/go_export.go")
  cat >"$TMP/go_ref.c" <<'EOF'
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "libgo_ref.h"
static uint64_t nanos(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec*1000000000ull+t.tv_nsec; }
int main(int argc, char **argv) {
    uint64_t n = strtoull(argv[1], 0, 10);
    GoInt64 result = 0;
    uint64_t start = nanos();
    for (uint64_t i = 0; i < n; i++) result = kirn_go_reference_add(20, 22);
    double ns = (double)(nanos() - start) / (double)n;
    printf("go_export_call_ns=%.3f result=%lld\n", ns, (long long)result);
    return result == 42 ? 0 : 1;
}
EOF
  "$cc_ref" -O2 -std=c11 -D_POSIX_C_SOURCE=200809L -I"$TMP" \
    "$TMP/go_ref.c" -L"$TMP" -lgo_ref -Wl,-rpath,"$TMP" -o "$TMP/go_ref"
  "$TMP/go_ref" "$ITERATIONS"
else
  echo "SKIP go_export_call_ns (Go/cgo unavailable)"
fi

if command -v python3-config >/dev/null 2>&1 && command -v "$cc_ref" >/dev/null 2>&1; then
  cat >"$TMP/python_ref.c" <<'EOF'
#include <Python.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
static uint64_t nanos(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec*1000000000ull+t.tv_nsec; }
int main(int argc, char **argv) {
    uint64_t n = strtoull(argv[1], 0, 10);
    Py_Initialize();
    PyRun_SimpleString("def kirn_reference_add(a, b): return a + b");
    PyObject *mainmod = PyImport_AddModule("__main__");
    PyObject *fn = PyObject_GetAttrString(mainmod, "kirn_reference_add");
    PyObject *args = PyTuple_New(2);
    PyTuple_SET_ITEM(args, 0, PyLong_FromLong(20));
    PyTuple_SET_ITEM(args, 1, PyLong_FromLong(22));
    PyObject *result = NULL;
    uint64_t start = nanos();
    for (uint64_t i = 0; i < n; i++) { Py_XDECREF(result); result = PyObject_CallObject(fn, args); }
    double ns = (double)(nanos() - start) / (double)n;
    long long value = PyLong_AsLongLong(result);
    printf("python_capi_call_ns=%.3f result=%lld\n", ns, value);
    Py_XDECREF(result); Py_DECREF(args); Py_DECREF(fn); Py_Finalize();
    return value == 42 ? 0 : 1;
}
EOF
  # python3-config supplies the active interpreter's headers and embed flags.
  "$cc_ref" -O2 -std=c11 -D_POSIX_C_SOURCE=200809L \
    $(python3-config --cflags --embed) "$TMP/python_ref.c" \
    -o "$TMP/python_ref" $(python3-config --embed --ldflags)
  "$TMP/python_ref" "$ITERATIONS"
else
  echo "SKIP python_capi_call_ns (python3-config/compiler unavailable)"
fi

if command -v ruby >/dev/null 2>&1 && command -v pkg-config >/dev/null 2>&1 &&
   pkg-config --exists ruby-3.4 2>/dev/null; then
  cat >"$TMP/ruby_ref.c" <<'EOF'
#include <ruby.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
static uint64_t nanos(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec*1000000000ull+t.tv_nsec; }
int main(int argc, char **argv) {
    uint64_t n = strtoull(argv[1], 0, 10);
    ruby_init(); ruby_init_loadpath();
    int state = 0;
    rb_protect((VALUE (*)(VALUE))rb_eval_string, (VALUE)"def kirn_reference_add(a,b); a+b; end", &state);
    if (state) return 2;
    ID id = rb_intern("kirn_reference_add");
    VALUE args[2] = { INT2NUM(20), INT2NUM(22) };
    VALUE result = Qnil;
    uint64_t start = nanos();
    for (uint64_t i = 0; i < n; i++) result = rb_funcallv(Qnil, id, 2, args);
    double ns = (double)(nanos() - start) / (double)n;
    printf("ruby_capi_call_ns=%.3f result=%lld\n", ns, (long long)NUM2LL(result));
    ruby_cleanup(0);
    return NUM2LL(result) == 42 ? 0 : 1;
}
EOF
  "$cc_ref" -O2 -std=c11 -D_POSIX_C_SOURCE=200809L \
    $(pkg-config --cflags ruby-3.4) "$TMP/ruby_ref.c" \
    -o "$TMP/ruby_ref" $(pkg-config --libs ruby-3.4)
  "$TMP/ruby_ref" "$ITERATIONS"
else
  echo "SKIP ruby_capi_call_ns (Ruby development package unavailable)"
fi
