# Kirn benchmarks

Kirn performance claims must come from a reproducible run of
`scripts/bench_linux.sh`; the script builds the same recursive `fib(20)` program
with Kirn, Rust, and Go, checks the output, and reports separate build and run
medians. It is a measurement harness, not a universal language ranking.

Run it from the repository root with:

```sh
bash scripts/bench_linux.sh --runs 3 --json /tmp/kirn-bench.json
```

## Reference run

A historical three-run Linux sample on 2026-11-04 (the former `fib(30)` workload)
produced these run medians:

| compiler | run median |
| --- | ---: |
| Kirn `build --release` | 0.007206 s |
| Rust `rustc -O` | 0.007933 s |
| Go `go build` | 0.013476 s |

The sample is useful as a regression point for the scalar native AOT path. It
does not establish a general performance ranking: machine, toolchain versions,
thermal state, and benchmark shape all affect the result. Build medians are
reported separately because compilation and execution answer different
questions.

The bundled VM, bytecode quickening, and opt-in native-JIT tier are reported separately
from native AOT. Native JIT compilation requires `clang++` and is enabled with
`KIRN_VM_JIT_NATIVE=1`; unsupported functions transparently remain on the VM.

## Phase 13 comparison run

A three-run Linux sample on 2026-12-03 used `fib(20)` and measured the same
Kirn source in release/native and bundled-VM modes:

| compiler/mode | run median |
| --- | ---: |
| Kirn `build --release` | 0.005121 s |
| Kirn bundled VM | 0.760457 s |
| Kirn bundled VM + quickening | 0.757916 s |
| Kirn bundled VM + native JIT | 0.258381 s |

The release/native path was approximately 131x faster than the bundled VM in
this sample (approximately 148x), exceeding the plan's 2x comparison criterion for the existing
hot scalar workload. Native JIT was approximately 2.9x faster than the
unquickened bundled VM on the same workload; quickening alone was effectively
neutral in this run. Results are workload- and machine-specific.
