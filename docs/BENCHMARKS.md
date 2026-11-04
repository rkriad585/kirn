# Kirn benchmarks

Kirn performance claims must come from a reproducible run of
`scripts/bench_linux.sh`; the script builds the same recursive `fib(30)` program
with Kirn, Rust, and Go, checks the output, and reports separate build and run
medians. It is a measurement harness, not a universal language ranking.

Run it from the repository root with:

```sh
bash scripts/bench_linux.sh --runs 3 --json /tmp/kirn-bench.json
```

## Reference run

A three-run Linux sample on 2026-11-04 produced these run medians:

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

Phase 13's JIT and its 2x hot-suite exit criterion remain open. Until a JIT is
implemented and measured, Kirn documentation must describe this result as
native AOT, not JIT performance.
