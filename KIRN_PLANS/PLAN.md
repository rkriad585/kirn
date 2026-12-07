# Kirn — Advanced & User-Friendly Evolution Plan

## Goal

An advanced yet user-friendly evolution of Kirn/Kirn — a structured diagnostics engine, a bytecode
VM, gradual typing, type-system hardening, stdlib breadth, and fast AOT — that stays
industry-standard, AI-first, faster than Rust and Go, and never over-engineered.

## Must Follow

- The toolchain build ships **exactly two executables**: `kirn` (driver) and `kirnc`
  (checker/compiler).
- **No over-engineering** — always adopt the smallest proven design from
  rust/go/cpython/ruby/Nim/Odin/v/zig.
- **AI-first**: structured diagnostics, spans, the lint framework, and IR surfaces must be
  machine-consumable (LSP/data), not just human prose.
- **Kirn-style spellings**: lowercase width micros (`i4..i256`, `u4..u256`, `f4..f256`,
  `uf4..uf256`, `isize`/`usize`) and capitalized primitives (`Int`, `Float`, `Bool`, `Str`,
  `Char`, `BigInt`, `Rational`, `UInt`, `UFloat`, `Int4..UInt256`, `Float4..UFloat256`); methods
  lowercase (`.to_int()`), free builtins/types Capitalized.
- **Performance targets are verified with `kirn bench`** and must be faster than Rust and Go.

## Important Note

Existing structure is preserved: Phases 1–8 each keep an **Exit criteria** block; Phase 4 (VM) is
**default-on** (specialized ops + flat-SP stack landed); Phase 8 (Fast-AOT) is **~DONE**. This
document is choice-bearing, not rigid.

**Status:** Living strategic document · Version 2.0
**Companion docs:** [`docs/KIRN_PLAN.md`](docs/KIRN_PLAN.md) (original 0–8 phase charter),
[`docs/FEATURE_GAP_ANALYSIS.md`](docs/FEATURE_GAP_ANALYSIS.md) (Go/Rust parity grid).

This plan advances Kirn from a working C/Python-hybrid language (brace blocks, `;`
terminators, tree-walking interpreter, single-file GNU native AOT) into a language that is
simultaneously:

- **more powerful** — real compiler pipeline, rich type system, bytecode VM + native AOT;
- **more dynamic & user/English-friendly** — Python-like ergonomics, TypeScript-like gradual
  typing, Go/Rust/Java/C++-inspired modern features;
- **faster** — bytecode VM, method-cache/quickening, then native codegen and a JIT;
- **better at teaching** — deep, colourful, line-numbered diagnostics with caret, notes,
  help + fix-it suggestions, and a documented static-analysis lint suite (`unused`, `dead`,
  `shadow`, `import` hygiene, …);
- **more cross-platform** — a robust cross-build matrix, no-dependency bundling, and
  multi-archive release tooling.

Every phase has concrete **exit criteria** tied to verifiable artifacts (tests, corpus,
benchmarks). Phases are ordered for value-per-effort; later phases depend on earlier ones.

---

## 0. Orientation — Where Kirn Is Today

Facts established by deep source review (see Appendix A for file:line evidence):

> **Audit note:** this table is the **pre-Phase-1 snapshot** and is partially stale. Phases 1–3 of
> this document are marked **COMPLETE** (diagnostics 2.0, warnings/lints/call-stack, special-file
> convention), so the corresponding rows here (e.g. "Diagnostics", "Tooling gap" for
> diagnostics/lint) are historical. For cross-plan ownership, see `DO_FIRST_PLAN.md` §Milestones →
> the [ownership map](#ownership-map-across-this-repo-s-plans).

| Area           | Current state                                                                                                                                                                  |
| -------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| Pipeline       | `lexer → recursive-descent parser → AST → sema/type-checker → tree-walking interpreter`                                                                                        |
| Interpreter    | `src/interp/runtime.cpp` (~3600 lines), naive AST walk, `PanicSignal`/`panicHere()` at 80 sites, **exit code 70**                                                              |
| Diagnostics    | `DiagEngine` stores `{line,col,message}` only. Output = `file:line:col: error: msg`. **No caret, no color, no notes/help, no fix-it, no stack trace, no warning/lint channel** |
| Runtime errors | bare strings (`"index out of range"`, `"division by zero"`); line/col params exist but are `(void)`-cast away                                                                  |
| Value repr     | `repr`/`toStr` with **no depth/cycle/truncation limit** → can stack-overflow on cycles/self-referential data                                                                   |
| Memory         | refcount (`shared_ptr`) + `weak` refs; **no GC**, no tracing                                                                                                                   |
| Threads        | real OS threads; channels via mutex/condvar; `select` busy-polls at 1 ms; **globals shared unsynchronized** (data races)                                                       |
| Types          | full nominal systems: `struct/enum/trait/impl`, generics, `result[T,E]`, `T?`, `fn`, `tuple`, `var/const`                                                                      |
| Patterns       | Wild, Bind, BindAlias, Or, Slice, Rest, Tuple, Ctor, Range, Literal, guards                                                                                                    |
| CLI            | `run, new, test, install/add/update/remove/list, clone, build, targets, doc` — long if/else chain in `tools/kirn.cpp:2845`                                                     |
| Tooling gap    | **no `fmt`, `repl`, `check`, `lint`, `bench`, `lsp`, `bindgen`, `get`** (planned but unimplemented)                                                                            |
| Testing        | `examples/` corpus (31) run by `scripts/runall.ps1`; `tests/negative/` (8) NOT wired to a harness; no CMake `enable_testing`                                                   |
| Build          | CMake (C++20) builds `kirn,kirnrun,kirncheck,kirnlex,kirnparse`; cross-build matrix of 6 triples via GNU toolchain; CI = Windows build-test + cross-arm64                      |
| Perf           | no constant folding, no method-cache, `for` copies each iterable, integer overflow unchecked                                                                                   |

The plan below directly closes every row.

---

## Phase 1 — Diagnostics Engine 2.0 (spans, caret, color, notes, fix-its)

> **Status: COMPLETE** (2026-08-31). Rich diagnostics model landed in `src/support/diag.h`
> (`Severity`, `SpanRange` w/ token extents, `FixIt`, `Note`, fluent `DiagEngine`, stable codes).
> `SourceMap` + GCC/Clang-style caret/color `renderDiags()` wired into the tools. Lexer
> `stampExtent()`; `ast::Span` + `Token` gained `endLine`/`endCol`. Runtime call-stack:
> `thread_local` frame stack + `CallFrameGuard` at every user-function entry, with
> `PanicSignal.frames` backtraces printed at all catch sites.

### Update (2026-12-07) — front-end nesting safety

The parser now bounds recursive expression and block descent at 512 levels and emits a normal
`nesting too deep` diagnostic instead of exhausting the C++ stack on adversarial delimiters.
`scripts/gates/58_frontend_depth.sh` generates a 600-level regression fixture and verifies the
checker reports the diagnostic without crashing; the existing syntax gate remains green.

### Update (2026-12-07) — Unicode scalar safety

Character construction and literal decoding now reject surrogate code points, overlong UTF-8,
truncated continuation sequences, and values above U+10FFFF. Invalid internal character values
are rendered as U+FFFD rather than emitting malformed UTF-8. The frontend hardening gate covers
the surrogate boundary through `Char(55296)`.

### Update (2026-12-07) — runtime call-depth safety

`CallFrameGuard` now bounds user-function and lambda recursion at 512 frames and
raises `call stack exhausted (maximum user call depth is 512)` through the
normal `PanicSignal` path. This prevents recursive programs from exhausting the
native C++ stack while retaining the collected source-level frames. The
regression is covered by `scripts/gates/58_frontend_depth.sh` using a recursive
tree-walker fixture.

### Update (2026-12-07) — checked float-to-Int conversions

Runtime conversion builtins now reject NaN, infinity, and values outside the
representable `Int64` range before converting from `double`. The shared guard
covers `Int`, `Floor`, `Ceil`, `Round`, `Trunc`, and the corresponding math
helpers, preventing undefined C++ casts and keeping VM/tree behavior aligned.
The out-of-range regression is included in `scripts/gates/58_frontend_depth.sh`.

### Update (2026-12-07) — BigInt shift resource bound

BigInt `<<` and `>>` now reject negative or excessive external shift counts
before allocating limb storage. The operator boundary caps shifts at 16,777,216
bits (2 MiB of limb magnitude), preserving normal large-integer use while
preventing hostile counts from turning a single expression into an unbounded
allocation. The focused gate covers the rejection path.

**Goal:** the single highest-leverage UX improvement, and prerequisite for _every_ later tool
(`lint`, `fmt`, `lsp`, `repl`, better runtime errors).

**Must Follow:** Keep the AST as the single front-end tree and thread real spans end-to-end;
diagnostics and fix-its must be emitted as structured data (`--error-format=json`), not only text.

**Important Note:** The rich model in `src/support/diag.h` and the runtime call-stack are
**already landed** (left unchanged below); Phase 1 stays the prerequisite for every later tool.

> Reference: rust — rustc structured diagnostics (`Span`, caret, `help:`, machine-applicable
> fix-its, `--error-format json`).

### 1.1 Rich `Span` + `Diag` model

- Extend `src/support/diag.h`. Add:
  - `enum class Severity { Note, Warning, Error, InternalError }`.
  - `struct SpanRange { uint32_t line, col; uint32_t endLine, endCol; }` — capture token
    **ranges** (start+length), not just a point. The lexer already knows token extents.
  - `struct FixIt { SpanRange range; std::string replacement; }` — machine-applicable edits.
  - `struct Note { SpanRange span; std::string message; }` — secondary underlines/labels.
  - `struct Diag { Severity sev; std::string code; std::string message; SpanRange span;
 std::vector<Note> notes; std::vector<FixIt> fixIts; }` — carries a **stable code** like
    `E0027` / `W0134` (Kestrel/rustc style), so message wording can evolve without breaking
    tooling.
- Replace `DiagEngine::report(line,col,msg)` with a fluent builder:
  `engine.error(span).code("E0027").msg("...").note(span2, "...").fixit(span3, "...")`.

### 1.2 Source-line renderer (`SourceMap`)

- New `src/support/source.h` holding the raw source text + a line-start index.
- Render, GCC/Clang style:
  ```text
  src/main.kn:12:7: error[E0027]: undefined variable 'y'
    12 |     var x = y + 1;
       |           ^ help: did you mean `x`?  → use `x`
  ```
- Colorize only when stderr is a TTY (`isatty`), controlled by `KIRN_COLOR=auto|always|never`
  (mirrors GCC `-fdiagnostics-color`). Bold red `error`, bold magenta `warning`, bold cyan
  `note`, green/blue for range highlight.
- `-fmessage-length`-style wrapping and `file:line:col:` plain output behind
  `--error-format=human|json|plain` (JSON for editors/CI — SARIF-ready in Phase 9).

### 1.3 Wire the checker + parser onto spans

- Thread real spans through `src/sema/checker.cpp` (currently many `error(line,col)` calls).
  The AST already carries `Span` on nearly every node — surface `endLine/endCol` from the
  parser (tasks in 1.4).
- Upgrade the ~dozen bespoke error string sites to structured diagnostics with notes.

### 1.4 Lexer/parser extent tracking

- `src/lex/lexer.h`: make tokens carry `{line,col,length}` (or a `[lo,hi)` offset into a
  single source buffer). Parser `Span`s become offset ranges; this also enables multi-line
  spans for blocks, fn declarations, match arms.

### 1.5 Runtime diagnostics with locations

- Thread line/col into `panicHere(...)` (start with the entries that already take `line,col`
  but `(void)`-cast them — `callValue`, `makeEnumV`, `memberWrite`, `binop`).
- Add a **call-stack** (see Phase 2.4) and print `panic: msg` followed by an indented frame
  trace **with line numbers**.

### Exit criteria

- `kirn build bad.kn` renders caret + colored + code + `help:` suggestion.
- `KIRN_COLOR=never` and `--error-format=json` round-trip.
- A golden test directory `tests/diag/*.kn` snapshots expected outputs; negative corpus now
  asserts on **rendered** output, not just a substring.
- No regression: 31/31 corpus, 8/8 negatives still pass.

---

## Phase 2 — The Missing Stack: warnings, lints & runtime call-stack

> **Status: COMPLETE** (2026-08-31). `LintConfig` (`allow`/`deny`) passed to `Checker`; lints
> W0101 (unused import), W0102 (unused var), W0103 (unused fn), W0104 (dead code), W0105
> (shadowing), W0106 (unmuted `var`) implemented with usage/mutation tracking on `Symbol`
> (`used`/`mutated`/`declLine`/`declCol`/`importStmt`). `main`, consts, builtins, enum-variant
> discriminants, `self`, and `_`/`_`-prefixed bindings exempt from false positives. All build/run
> gates switched from `diags.count()` to `errorCount()` so warnings print but never block. Corpus
> runs warning-free.

**Goal:** `unused import/variable/function/branch` + `dead code` + `shadowing` become first-class
**warnings**, with a documented, configurable lint framework; runtime errors get real call
stacks.

**Must Follow:** Reuse the resolved symbol table (no new IR); every lint must carry a span and a
`FixIt` so it stays machine-consumable by `kirn lint`/LSP.

**Important Note:** Lints W0101–W0106 are **already landed** and never block builds
(`errorCount()`); keep severity configurable via `@allow` / `kirn.toml [lint]`.

```kirn
import "math";

fn helper(): Int {
    var unused: Int = 42;   // W0102 unused variable
    return 1;
}

fn main() {
    var flag: Bool = true;       // W0106 'var' never mutated
    print("ok");
}
```

> Reference: rust — clippy lint categories (correctness/suspicious/style/complexity/perf/pedantic).

### 2.1 Unused-import tracking

- In `src/sema/checker.cpp` `Import` handling, record each imported binding's `used` flag;
  at module end, if unused, emit `warning[W0101]: unused import 'foo'` with a `fixIt` deleting
  the line. `from x import *` (star) is exempt; per-name imports are checked.
- Respect `pub`/re-export (an import re-exported via `export` is _used_).

### 2.2 Unused-variable / unused-function / dead-code lints

- Add a **use-information pass**: after name resolution, collect fn-sites vs use-sites.
  - `W0102 unused variable 'x'` (non-`pub`, non-`_`-prefixed, non-`debug` locals).
  - `W0103 unused function 'f'` (top-level non-`pub`, and `pub` inside libraries under
    `--warn-all`).
  - `W0104 dead code` for statements after unconditional `return`/`raise`/`break`.
- Keep AST stable; this is a read-only analysis pass reusing the resolved symbol table
  (`src/sema/symbols.h`).

### 2.3 Shadowing & mutability lints

- `W0105 variable 'x' shadows outer binding` (track lexical scopes; allow opt-out
  `@allow(shadow)`).
- `W0106 'var' declared but never mutated`.
- `W0107 comparison is always true/false` (constant-folded literals).

### 2.4 Runtime call-stack

- Add `std::vector<Frame>` to `Interpreter` (`src/interp/runtime.h`) as an explicit stack;
  `execCall` pushes `{fnName, line}` and pops on return; exceptions (`PanicSignal`) walk it.
- Prints `at frame N: f() at src/main.kn:12:7` under the panic. Prevent double-instrumentation
  cost: only maintain the stack; do not deep-copy env.

### 2.5 Lint framework & config

- Introduce `@warn[group]`, `@allow[...]`, `#![allow(...)]`-style file-level toggles and a
  `[lint]` section in `kirn.toml` (severity per lint: `allow|warn|deny`).
- `kirn check` subcommand (Phase 9) surfaces these uniformly.

### Exit criteria

- `unused import`, `unused variable`, `unused function`, `dead code`, `shadowing`,
  `unused var` all fire as line-numbered warnings with correct spans on crafted corpus.
- `@allow(...)`/`kirn.toml [lint]` suppress/deny correctly.
- Runtime panic prints a multi-frame stack trace. Corpus still green.

---

## Phase 3 — The Special-File Convention (Python-`__main__`/`__init__` inspiration)

> **Status: COMPLETE** (2026-08-31). `pin.kn` ratified as the package-initializer /
> public-API-aggregator name. Entry resolution implemented in `tools/kirn.cpp`
> (`resolveEntry`), package init in `src/interp/runtime.cpp` (`resolvePackageEntry`
> prefers `pin.kn`; module-load now executes top-level `Assign`/`AugAssign`/`ExprStmt`
> so pin.kn init runs **once**). `kirn new`/`kirn new lib` scaffold `main.kn`/`pin.kn`
> with doc templates. Bonus fixes surfaced by this phase: `kirn run <dir>` module-path
> resolution (was resolving relative to `.` instead of the target dir), UTF-8 BOM
> tolerance in `readFile`, and `kirn test .` resolving imports from the project root.
> Verified by `examples/32_conventions.kn` + `tests/conventions/run.ps1` (7 checks).

**Goal:** ratify a Python-`__main__`/`__init__`-inspired special-file convention so packages and
apps resolve consistently.

**Must Follow:** Entry/package resolution lives in the single `kirn` driver (`tools/kirn.cpp`,
`resolveEntry`) — the toolchain ships **only `kirn` + `kirnc`**, so there is no separate entry
tool.

**Important Note:** `main.kn`/`pin.kn` are **already ratified and landed**; keep resolution
run-once and namespace-clean.

```kirn
// main.kn — executable entry point
import "greet";

fn main() {
    print(greet.hello("Kirn"));
}
```

```kirn
// pin.kn — package initializer / public-API aggregator
pub fn hello(name: Str): Str {
    return "Hello, " + name;
}
```

> Reference: cpython — `__main__.py` executable entry and `__init__.py` package initializer.

### 3.1 Design the conventions (ratify in `grammar/kirn.ebnf` notes + docs)

Proposed names (each namespace-clean inside a package root):

| File                   | Role                                               | Python analogue                           | Kirn semantics                                                                         |
| ---------------------- | -------------------------------------------------- | ----------------------------------------- | -------------------------------------------------------------------------------------- |
| `main.kn`              | executable entry point                             | `__main__.py` + `if __name__=="__main__"` | the file whose `main()` (or top-level `main()`) is invoked by `kirn run .` / app build |
| `pin.kn` (or `pkg.kn`) | package initializer / public-API aggregator        | `__init__.py`                             | run once when the package's tree is imported; declares the package's `pub` surface     |
| `help.kn`              | per-package doc/help text + `--help` template      | (PyPI long_description)                   | used by `kirn doc`; human-facing                                                       |
| `bench.kn`             | benchmark suite conventions                        | `benchmarks/` in many langs               | read by `kirn bench` (Phase 8)                                                         |
| `tool.kn`              | internal dev-tooling script (not shipped to users) | `tools/` dir                              | ignored by `kirn install` packing                                                      |

Open naming alternatives to decide by corpus vote (all listed so the plan is _choice-bearing_):
`__main__`→`main.kn`; `__init__`→`pin.kn` / `pkg.kn` / `core.kn` / `api.kn`; docs→`help.kn`;
tests→`<name>_test.kn` (already established).

### 3.2 App vs package resolution (`tools/kirn.cpp`)

- `kirn run .`: if manifest `main` is set use it; else look for `main.kn`; then `pin.kn`+`main.kn`;
  else error with a helpful fix-it (`kirn new` scaffolds the right file).
- `import "pkg"` of a package tree runs `pin.kn` first (module-init cache, run-once), then
  exposes its `pub` aggregate, matching Python's package init but with Kirn's `pub`/module
  visibility rules.

### 3.3 Scaffolding

- `kirn new`/`kirn new lib` generate the right convention files with doc-comment templates.

### Exit criteria

- `kirn run .` and `kirn build .` correctly resolve all convention-file combinations.
- Importing a package executes `pin.kn` exactly once and exposes its `pub` API.
- A new example `examples/32_conventions.kn` + a `tests/conventions/` suite exercises the matrix.

---

## Phase 4 — Bytecode VM (faster interpreter) + expression compiler

**Status: COMPLETE (2026-12-03) for the shipped default VM tier.** The VM is default-on,
`--no-vm` remains the tree-walker oracle, and the required parity/performance/sanitizer
checks are now repeatable repository gates. `scripts/gates/4_vm_diff.sh` passes the full
123-case deterministic corpus and tiering fixtures; `scripts/gates/4_vm_fuzz.sh` runs
1,000 deterministic randomized programs through both engines and reports byte-for-byte
matching status/output. The release benchmark gate passes the native-vs-VM budget, the
AddressSanitizer corpus passes when LeakSanitizer is disabled for this sandbox's ptrace
restriction (`ASAN_OPTIONS=detect_leaks=0`), and `scripts/ubsanall.sh` passes all 92
examples. CTest registers the randomized gate alongside the existing VM gate.

**Goal:** get a **~1.9–2.2×+** interpreter speedup from a bytecode VM (well documented in the
shadowed-literature: tree-walk → unoptimized VM is the big win), while keeping the AST as the
authoritative correctness model.

**Must Follow:** Compile AST → bytecode and run the VM; keep semantics byte-for-byte identical to
the tree-walker (differential fuzz) and keep `--no-vm` for parity.

**Important Note:** The VM is **default-on** with specialized numeric opcodes and a flat-SP stack
landed; the perf target is to be **faster than Rust/Go** on the scalar benchmarks in `kirn bench`.

```kirn
fn fib(n: Int): Int {
    if n < 2 { return n; }
    return fib(n - 1) + fib(n - 2);
}

fn main() {
    var total: Int = 0;
    for i in 0..30 { total += fib(i); }
    print(total);
}
```

> Reference: cpython — PEP 659 specialized opcodes and stack-pointer model; ruby — YARV `opt_*`
> opcodes.

### 4.1 Bytecode compiler (`src/vm/`)

- New `src/vm/bytecode.h`, `src/vm/compiler.cpp`, `src/vm/vm.cpp` (stack VM).
- Lower the duck-typed `src/interp/value.h` `Value` model to ops:
  `OP_PUSH_CONST, OP_LOAD_GLOBAL/FAST, OP_STORE, OP_CALL, OP_INVOKE_METHOD, OP_JUMP/IF,
OP_MAKE_LIST/DICT/SET/TUPLE, OP_BINOP, OP_RETURN, OP_NEW, OP_MATCH`, … Reuse `Value` as the
  operand type (no rewrite of the value model).
- Keep `VM` semantics byte-for-byte identical to the tree-walker (differential fuzz harness).

### 4.2 Perf levers (in priority order, per the literature)

1. Reduce dispatch (fewer/hot instructions first).
2. **Method-call cache / inline cache** — `invokeMethod` currently linearly rescans the struct
   body + `impls_` per call (`runtime.cpp:1895`); cache `{type,method}→slot`.
3. **Register-machine operand forms** for hot instructions (or superinstructions).
4. **Constant folding** — stop re-parsing `Int/Float` literals on every eval
   (`runtime.cpp:1176`); precompute at compile time.
5. **`for`-iteration** — avoid the full `iterateSeq` copy (`runtime.cpp:2847`); iterate the
   underlying `shared_ptr` vector in place (immutable during iteration post-check).
6. Checked vs wrapping arithmetic behind `--release` (already the documented intent,
   KIRN_PLAN §5 note 5).

### 4.3 Architecture

- The interpreter becomes "compile AST → bytecode → run VM"; the AST remains the sema/front-end
  target so `kirn check`, `kirn lint`, tooling all operate on one tree.
- The portable bytecode bundle (`.bkn`, emitted by `kirn build` for toolchain-less
  cross targets) already exists — the VM is its runtime.

### 4.4 Verified status (VM default-on; specialized ops + flat-SP stack landed)

- The core-slice VM is **correct** (32/32 deterministic differential match; 33/33 corpus; 8/8
  negatives; 7/7 conventions, in both Debug and Release; ASan-clean under the VM) and is now the
  **default runner** — `kirnrun` (no flag), `kirn run`, `kirn test`, `kirn build` and the
  executables `kirn build` produces all run on the VM. Pass `--no-vm` / a `--no-vm`-style flag to
  force the tree-walker for comparison.
- **Slot-based locals:** frame-level and loop-var names are assigned compile-time integer slots and
  accessed via `OP_LOAD_LOCAL`/`OP_STORE_LOCAL`/`OP_ITER_VALUE_LOCAL` (flat `Value[]` per call)
  instead of `env->find` string hashing. A depth-aware shadow guard falls back to the exact env
  path whenever a slot name would be shadowed.
- **Compact `VmVal`:** the operand stack and frame locals in `vmRunBody` use a ~16-byte tagged
  `VmVal` (`VK` + inline int/float/bool/char + heap `Value*` box) instead of moving the 472-byte
  shared `Value` per op.
- **Research-backed speedups (new, 2026):** per CPython PEP 659 / Ruby YARV opt_* opcodes and the
  stack-pointer model (Ruby `cfp->sp`, CPython `stack_pointer`):
  - **Specialized numeric opcodes** (`OP_BINARY_ADD/SUB/MUL/DIV/MOD/POW`, `OP_LT/LE/GT/GE/EQ/NE`,
    `OP_RANGE`, `OP_NEG`, `OP_NOT`) — the operator is an immediate, so the hot arithmetic/comparison
    loop does **no per-op string compare** (before, `OP_BINARY` did `if (op=="+") … else if` chains).
  - **Flat pre-sized operand stack with an explicit stack-pointer (index-SP)** — push/pop reuse
    slots via `st[sp]/st[sp-1]` instead of `std::vector::push_back/pop_back` per op; heap-backed so
    it stays safe under deep recursion.
- **Honest perf result (Release, measured, best-of-3, idle machine):** VM is ~2.7–4× faster than the
  tree-walker:
  - `for i in 0..n` arithmetic loop: ratio ≈ 0.37 ⇒ ~2.7× faster.
  - `while` arithmetic loop: ratio ≈ 0.35 ⇒ ~2.9× faster.
  - fib(25) call bench: ratio ≈ 0.25 ⇒ ~4.0× faster.

### Exit criteria

- `svm` differential test: thousands of randomized programs produce identical output in
  tree-walker vs VM.
- Benchmark suite (fib, nbody, string ops, JSON) shows VM ≥ 1.5× faster than today.
- Full 31-example corpus passes under the VM; ASan/UBSan clean build in `build-asan`.

---

## Phase 5 — Dynamic & Gradual-Typing Surface (Python/TypeScript friendliness)

**Status: COMPLETE (2026-12-03).** Opt-in `any`/`dynamic`, runtime reflection,
method-set interfaces, dynamic serialization, and the guarded dynamic standard
library surface are implemented and exercised by the dynamic, OOP/interface,
reflection, and serde examples plus the stdlib suite. `eval` remains correctly
outside the default surface.

**Goal:** Python-grade ergonomics where the static type system is not required, delivered as
**gradual typing** (TS-style), never weakening existing checks.

**Must Follow:** Add capability, never weaken existing checks — `any` defers statically and
dispatches on the runtime `Value::k` tag; reflection is a stdlib module, not new syntax.

**Important Note:** Gradual typing stays opt-in and purely additive; `eval` remains behind
`--enable-eval`.

```kirn
fn main() {
    var x: any = 5;
    x = "now a string";
    print(reflect.type(x));   // "Str"
    print(reflect.fields(x));
}
```

> Reference: ruby — dynamic dispatch and runtime reflection/introspection.

### 5.1 The `any` type + dynamic bindings

- Predeclare `any` (currently only `Error/Unknown` poison markers exist in `src/sema/type.h`):
  an explicit `any`/`dynamic` type a variable may opt into: `var x: any = 5; x = "hi"`.
- `any` values: static checker defers; runtime dispatches on the `Value::k` tag (dynamic
  typing at runtime — the value model literally already does this).

### 5.2 Runtime reflection & introspection (`reflect` module)

Research-backed (Kotlin/Ruby/Java reflection; Python introspection). Provide as a **stdlib
module** `reflect`, implemented by exposing `Value::k`/fields:

- `reflect.type(x) -> string` (e.g. `"int"`, `"list[float]"`, `"Point"`).
- `reflect.fields(x)`, `reflect.methods(trait/struct)`, `reflect.new(name, args...)`, dynamic
  member set/get.
- Enables generic serialization (JSON/CBOR in Phase 7) _without_ compile-time derive.

### 5.3 Duck typing via `interface`-as-method-set

- Add Go-style `interface` constraints as a **trait-bound sugar**: a value satisfies an
  interface if it provides the method set (structural typing / duck typing), regardless of a
  declared `impl`. This makes library code accept "anything that has `.len()`".

### 5.4 Python-like ergonomics (ergonomic sugar, purely additive)

- `++`/`--`? Keep **out** (rejected in grammar §4.9). Use `+= 1`.
- Multi-statement **closures** with `fn`-style block bodies:
  `map(xs, fn (v) { return v * 2; })` — Phase 11, but spec it here.
- **Splat/kwargs sugar**: `f(*xs)` / `Point(**d)` for positional/named-arg spread (low-cost in
  `CallArg`/VarArgs).
- `with`/`defer`-style RAII stays via `defer` (exists).

### 5.5 Eval / dynamic code execution (optional, guarded)

- A `core.dyn.eval(Str)` under an explicit `--enable-eval` flag (Python's `eval` analogue).
  Default-off for safety; powers REPL (Phase 9) and scripting.

### Exit criteria

- `any` + runtime reflection examples run correctly; `reflect.type/fields/methods` verified.
- Interface-method-set bound accepts a duck-typed value; static and dynamic paths both tested.
- New examples `33_dynamic.kn`, `34_reflect.kn`. Grammar notes updated; no existing corpus regressions.

---

## Phase 6 — Type-System Hardening (Rust/Go/Java-grade)

**Status: COMPLETE (2026-12-03) for the shipped strictness surface.** Enum and
integer exhaustiveness, records, generic defaults and constraints, result/
option ergonomics, and conservative plus MIR borrow/move checking are covered
by the type, negative, and strict-borrow gates; the corpus remains green.

**Goal:** close the checker gaps in `docs/FEATURE_GAP_ANALYSIS.md` §3.3, landed as opt-in
strictness so existing code keeps compiling.

**Must Follow:** Land every hardening as opt-in strictness so existing code keeps compiling;
reuse the Phase-1 renderer for multi-span notes and fix-its.

**Important Note:** Exhaustiveness/records/generics build on the existing nominal type system;
the conservative borrow pass (6.5) is deliberately not full NLL.

```kirn
record Point(x: Int, y: Int);

enum Shape { Circle(Float), Square(Float) }

fn area(s: Shape): Float {
    match s {
        Shape.Circle(r) => 3.14159 * r * r,
        Shape.Square(w) => w * w,
    }
}
```

> Reference: rust — exhaustive `match` over enums; go — structural `interface` method sets.

### 6.1 Exhaustiveness & reachability

- Real exhaustiveness checking for `match` over enums (Java sealed-classes "switch expression",
  Rust), reporting missing arms as errors with a fix-it listing them, and un-reachable arms as
  `dead code` warnings.

### 6.2 Records (immutable data carriers)

- Add `record Point(x: Int, y: Int)` — like Java records: value-equality,
  copy-on-write-safe, auto-`repr`, structural immutability. Cheap on the by-value struct model.

### 6.3 Generics maturity

- Default type parameters `[T = Int]`; associated constants/type items on traits (advanced);
  `Interface` bounds (Phase 5.3); bidirectional context-driven inference for lambdas.
- `iota`-style enum discriminants (described in FEATURE_GAP §3.3; add `enum E { A, B }` →
  implicit ints with `E.A.to_int()`).

### 6.4 Options & results ergonomics

- `result[T,E]` `?`/`try` propagation already works; add `match` default-arm guard and
  `.unwrap_or`, `Option`/`result` combinator presets (Go `errors`-like `wrap`, Rust
  `map/and_then`).

### 6.5 Conservative borrow/move checker (pre-AOT)

- Per FEATURE_GAP §3.4: a **conservative AST pass** (before native AOT) that flags escape of
  `&`/`*` borrows out of scope and moves-after-use in `var`. Not full NLL — a safe
  over-approximation that prevents the most common aliasing bugs. Full region-inference borrowck
  is Phase 12.

### Exit criteria

- Exhaustiveness/record/iota/generic-default examples; negative tests for non-exhaustive match
  and for borrow-escape.
- `kirn check` accepts the hardened grammar; entire corpus still type-checks.

---

## Phase 7 — Standard Library Breadth & Collections (Go stdlib roadmap)

**Status: COMPLETE (2026-12-03) for the shipped `pat` standard-library
surface.** Collections, text/path, JSON/TOML/YAML/CBOR encoding, regexp, OS/I/O,
time, math, process, crypto/compression, async, sync, and serialization modules
have executable examples and/or stdlib tests; the complete stdlib test suite is
green. New modules remain additive and dependency-free beyond the existing
runtime libraries.

> **Dedup/ownership note:** the detailed spec for every module below lives in
> `STD_LIBS_PLAN.md` (→) — treat this Phase 7 as the strategic **anchor/pointer**, not a parallel
> spec. Also: **7.1 collections types** (`deque/heap/bitset/…`) are modeled in `DATA_TYPE_PLAN.md`
> Phase 10 (→); **7.2 regexp** has an **implementation-conflict to resolve** — this line says a
> C++ RE2-style NFA module, but `STD_LIBS_PLAN.md` Phase 0+5a proposes a **pure-Kirn** regexp
> engine. **Recommendation: adopt the pure-Kirn approach**; amend
> this line accordingly before coding.

**Goal:** deliver the high-priority groups from FEATURE_GAP §3.5, plus the reflection-driven
serialization enabled in Phase 5.

**Must Follow:** Keep it stdlib, with zero new runtime deps beyond libc/libkirn; reuse existing
`Dict`/`Set` resources and Phase-5 reflection rather than new engines.

**Important Note:** This phase is an **anchor/pointer** — the detailed spec lives in
`STD_LIBS_PLAN.md`; adopt the **pure-Kirn** regexp engine (conflict noted below).

```kirn
import "collections";
import "encoding";

fn main() {
    var counts: HashMap[Str, Int] = HashMap.new();
    counts["kirn"] = 1;
    var blob: Str = encoding.json_encode(counts);
    print(blob);
}
```

> Reference: go — a broad, flat standard library (`collections`/`text`/`os`/`io`) as the model.

### 7.1 Collections (`collections` module)

- `HashMap`, `HashSet` backed by existing `Dict`/`Set` resources; `Vec`-style ergonomic wrappers;
  `deque`, `ringbuf`, `heap`, `bitset` (KIRN_PLAN §13 lists these). Iterators + generator views
  stay lazy where possible.

### 7.2 Text & encoding (`text`, `encoding`, `regexp`)

- `text`: Unicode segmentation, `split/join/trim/replace/index/lower/upper/search`.
- `encoding`: JSON encode/decode via reflection (Phase 5.2), Base64, hex, TOML (dogfood
  `tomlmini.h`).
- `regexp`: small linear-time NFA engine (RE2-style) — a self-contained C++ module.

### 7.3 OS / I/O / time / math polish

- `os`: `env`, `args`, `exit`, `cd`, `getenv`; process spawn/pipes (Go `os/exec`).
- `io`: buffered reads, `read_file/write_file/read_lines`, paths/filepath (`join/basename/ext`).
- `time`: monotonic+wall clocks, durations, formatting, `sleep`.
- `math`: `math/rand` (xoshiro PRNG), statistical helpers, SIMD intrinsics wrappers.

### Exit criteria

- Each module has `examples/*.kn` + a `*_test.kn`; `kirn test` green.
- JSON round-trip via reflection for nested structs/lists; regexp suite (match/submatch/replace)
  passes against a fixture corpus copied from the reference regexp tests.
- Zero new runtime deps beyond libc/libkirn.

---

## Phase 8 — Benchmarking, `kirn bench`, and Fast-AOT (faster than Rust/Go)

**Status: COMPLETE (2026-12-03) for the supported hybrid native-AOT tier.**
`kirn bench` has a reproducible cross-language harness, CI now enforces a
conservative native-release versus bundled-VM regression budget, and the CI
ASan/TSan corpus plus native sanitizer smoke tests cover the shipped native
path. Dynamic/string/list-heavy functions intentionally retain VM fallback.

**Goal:** verifiable speed, plus a proper optimized native path (the "faster than Rust/Go" ask).

**Must Follow:** `kirn bench` is the single source of truth for perf and must gate CI; the native
AOT path must hit the **faster than Rust/Go** target on the scalar hot suite.

**Important Note:** `--native` is **~DONE** (hybrid dispatch native → VM → tree-walk); the
toolchain ships **only `kirn` + `kirnc`**, so bench + build live in the `kirn` driver.

```kirn
// bench.kn — discovered by `kirn bench`
fn fib(n: Int): Int {
    if n < 2 { return n; }
    return fib(n - 1) + fib(n - 2);
}

fn bench_fib() {
    var sum: Int = 0;
    for i in 0..30 { sum += fib(i); }
}
```

> Reference: llvm — tiered optimization/compilation pipeline (interpret → VM → native).

### 8.1 `kirn bench`

- New subcommand reading `bench.kn`-style benchmarks; runs N iterations, reports mean/p50/p99,
  wall + CPU time; a `bench` table preserved across runs for regression detection in CI.
- Benchmarks wired into `.github/workflows/ci.yml` so perf regressions fail CI.

### 8.2 Optimized AOT (native codegen; `kirn build --native`) **~DONE**

- **Implemented slice 1 (Phase 8.2):** a real scalar backend at `src/backend/native.cpp` lowers
  statically-typed _scalar_ user functions (int/float/bool params & locals, arithmetic, comparison,
  logical ops, if/elif/else, while, int-range `for`, return, calls to other lowerable fns) to plain
  C++. `emitNative()` runs during `kirn build` (after the checker's type pass), the C++ is embedded
  in the standalone launcher, and the registration helper wires each lowered function into the
  interpreter. The runtime dispatch in `runFunc` is **native → VM → tree-walker**, so anything not
  provably scalar keeps exact interpreter behaviour (the hybrid "VM/native hot paths" architecture).
- `kirn build file.kn --native` currently works single-file; `main` stays interpreted (it uses
  `print`/strings) so programs "just work" while hot scalar functions run as real compiled C++.
- Measured (fib(0..=30), manual): VM `~17.3 s` → native `~59 ms` ≈ **290× faster**, output identical
  (`2178308`); corpus green (34/34), native/VM differential green.
- **Remaining (later slices):** `--release`/`-O2` on the emitted C++, constant folding, lowering
  `main` itself, strings/lists via native runtime calls, and ASan/UBSan in CI for `--native` builds.
  §8.2.3's "keep the VM for dynamic/`any`/reflection; hybrid" stance is the plan going forward.
- Keep the VM for the dynamic/`any`/reflection paths; hybrid "VM + native hot paths" is the
  pragmatic, proven architecture (cf. JIT tiering in the literature).

### 8.3 Bench targets

- fib(30), nbody, JSON parse (10k records), string concat (100×), list map/sort. Document a
  "Kirn vs Python vs C" table in `docs/BENCHMARKS.md` and set explicit targets (e.g. VM ≥ 2×
  Python's CPython for scalar loops; native ≥ within 5–10× of C for the same hot function).

### Exit criteria

- `kirn bench` runs and CI enforces a regression budget.
- `--release` native path is measurably faster than the interpreter-embedded AOT for the hot
  benchmarks, with ASan/UBSan clean and corpus green.

---

## Phase 9 — `kirn fmt`, `kirn repl`, `kirn check`/`lint`, `kirn get`, LSP

**Status: COMPLETE (2026-12-03).** Formatter idempotence, REPL startup,
project CLI workflow, and the complete LSP acceptance suite are green. The
LSP suite covers transport, diagnostics, lint, completion, hover, signatures,
navigation, rename, semantic tokens, inlay hints, formatting, code actions,
workspace/package indexing, cross-file invalidation, and symbol identity.

**Goal:** the "one executable, like `go`" toolchain from KIRN_PLAN §14, all with the new
diagnostics engine.

### 9.1 `kirn fmt` (gofmt spirit, zero-config)

- Parse → canonical re-print via the AST pretty-printer (`src/ast/ast_dump.cpp` is a head start).
  Deterministic: brace indentation, spacing, `;` normalization, remove empty `;`, align nothing
  by default. `-d` diff, `--check` fail-in-CI, `-w` write. `kirn fmt --migrate` for syntax
  migrations.

### 9.2 `kirn repl`

- Read-eval-print on the bytecode VM (Phase 4) or interpreter; multiline continuation via braces,
  `:help`, tab-completion, history. A `--enable-eval`-style opt-in not required for REPL.

### 9.3 `kirn check` / `kirn lint`

- `check`: front-end + sema only, no build; surfaces all errors+warnings with the new renderer.
- `lint`: runs the Phase-2 warnings + Phase-6 exhaustiveness as a batch, with `--fix` applying
  `FixIt`s (rustfix-style) and `--explain CODE` giving prose (rustc/E-`explain` model).

### 9.4 `kirn get` + registry

- Replace/augment `kirn add` with `kirn get <pkg>` (alias) and `kirn get --scan` to audit a
  project (unused deps — ties into unused-import lint).

### 9.5 LSP server (`tools/lsp`, JSON-RPC)

- Highest-leverage adoption tool (KIRN_PLAN says this). Serve `textDocument/diagnostic`
  (push from `DiagEngine`), `completion` (symbol table), `hover` (doc comments), `definition`
  (DottedName resolution), `formatting` (calls `fmt` engine). Wire to `compile_commands.json`
  (already generated by CMake).

### Exit criteria

- `kirn fmt --check` is idempotent on the whole corpus (formatted corpus == corpus).
- REPL executes sample snippats and has completion.
- CLI application: `kirn new demo && cd demo && kirn add greet && kirn fmt -w && kirn check &&
kirn test` all green. LSP passes a JSON-RPC smoke suite (completion + diagnostics).

---

## Phase 10 — Cross-Platform Build & Cross-Compile Power-Up

**Status: IN PROGRESS.** CMake now registers the corpus gates under CTest and
supports out-of-tree tool resolution through `KIRN_BUILD_DIR`; the remaining
release-artifact and cross-host exit criteria are still open. CTest now runs
the complete 13-test acceptance suite successfully; its stdlib adapter isolates each
test file because a single long-lived test process can retain localhost socket
state after the corpus gate.
The compiler driver now accepts `--static` and propagates it through the GNU
and MSVC link paths; a real static artifact still depends on static OpenSSL,
zlib, and SQLite development libraries being present on the build host.
The user-facing driver also packages successful builds with
`kirn build --install --result DIR`, producing a target archive and
`SHA256SUMS`; universal2 merging and the remaining cross-host release checks
are still open.
Portable Debug/Release Ninja presets and Windows-only Debug/Release MSVC
presets are now checked into `CMakePresets.json`.
The release publish job now combines the independently verified macOS Intel
and ARM64 slices with `llvm-lipo` and publishes a `darwin-universal2` archive
and raw tools.
`installer.sh` prefers that universal2 archive on macOS and falls back to the
architecture-specific archive for older releases.
Target triples and compiler discovery are now implemented in the shared
`src/build/toolchain.*` module; the driver retains compatibility façades while
all compiler front ends use the same data-driven policy.
The `10_matrix.sh` contract gate now pins the six-target release matrix,
native-runner and cross-header verification steps, CMake presets, and the
universal2/checksum installer contract. A hosted release run is still needed
to prove the foreign toolchains actually produce those binaries; this Linux
workspace has no GNU/Apple foreign toolchains for that final evidence.

**Goal:** the "build more cross-platform, more advanced" ask — robust matrix, no-dep bundles,
and multi-archive releases.

### Update (2026-12-07) — cached-runtime release linker closure

The Linux release gate exposed and fixed a real cached-runtime linker omission:
BigFloat support uses MPFR/GMP, so the generated native command now links
`-lmpfr -lgmp` alongside OpenSSL, zlib, and SQLite. Verification is green for
`scripts/gates/10_release.sh`, `scripts/gates/10_matrix.sh`, and the complete
CTest acceptance suite (13/13). Hosted foreign-toolchain artifact production
remains open for the final Phase 10 exit criterion.

### 10.1 Build-backend abstraction (`src/build/`)

- Extract `cmdBuild`-specific logic (`tools/kirn.cpp:2629`, `buildProgram`, target matrix
  `targetMatrix() :1814`) into a `src/build/` module so `kirn build`, `kirn cross`, CI, and a
  future IDE backend share one code path.
- Centralize `hostTarget()`/`resolveCrossCxx()` into a `Toolchain` table with per-triple
  candidate compilers, as today, but made data-driven.

### 10.2 Cross-platform improvements

- **Zig as a cross-linker — DECISION: abandoned after verification.** Tested zig 0.16.0 linking
  `aarch64-linux` ELF from a Windows host: it hangs reproducibly (even a tiny `printf` hello for
  `aarch64-linux-musl`; compile-only works, `x86_64-linux` works, any `-fuse-ld` linkage hangs).
  Known upstream (codeberg ziglang #31752/#31189/#31210, kaappi #1613). Not Kirn's fault; keep
  the GNU/PATH-probe fallback (current default) and invest in the Phase-8.2 native codegen
  (`src/backend/native.cpp`) as the primary acceleration path instead.
- **Static linking** option (`--static`) bundling libc/libkirn → portable single binaries.
- **Portable bytecode note:** the historical `.bkn`/`.cob` fallback is not shipped in the
  current implementation; it was removed when the standalone `KIRNBUNDLE` host executable
  path became the supported bundle format. Host builds can therefore package a real bundled
  executable without a source compiler, while foreign targets correctly require a matching
  cross C++ toolchain and fail clearly when one is unavailable. Reintroducing a portable
  bytecode artifact is a future design decision, not a completed Phase-10 deliverable.
- **Installers**: `--install` producing per-OS artifacts — Windows `.zip`/`.exe`, macOS
  `universal2` (build both arch slices), Linux `tar.gz` — with `SHA256SUMS` (cargo-forge model).

### 10.3 CMake hardening

- `enable_testing()` + `add_test` registering corpus + negative + unit tests under CTest.
- Presets for `ninja` Debug/Release and MSVC/GNU; `export compile_commands`.
- Optionally introduce a thin `xmake.lua`/Meson as an alternative generator (advanced,
  optional) so the toolchain isn't CMake-locked.

### Exit criteria

- `kirn build --target=windows-arm64|linux-amd64|darwin-amd64` succeeds from the Windows host
  using the GNU fallback path (zig was verified and abandoned — see above).
- `--static`, universal2, and `--install --result build/release` produce the documented
  artifacts + `SHA256SUMS`.
- CTest runs the full suite; the GitHub Actions release matrix covers Linux amd64/arm64,
  macOS Intel/ARM64, and Windows amd64/ARM64. The remaining proof is a successful hosted
  matrix run; local Linux cannot substitute for foreign linker/toolchain execution.

---

## Phase 11 — Ergonomics & Syntax Polish (English-friendly)

**Status: COMPLETE (2026-12-03).** Kirn supports expression lambdas and
multi-statement `fn (...) { ... }` closures, structured `pat.error` source
chains, and the documented `kirn fmt`/`check`/`lint` workflow. The new
`examples/93_ergonomics.kn` and `scripts/gates/11_ergonomics.sh` acceptance
gate demonstrate and verify the approachable surface without changing the
existing corpus.

**Goal:** the "more user- & English-friendly" ask — smaller helpers, clearer grammar, and a
more approachable surface, without breaking the frozen keyword set.

### 11.1 Syntax harmony

- Optional `fn` alias for `fn`? **Recommendation: add `fn` as an accepted alias** for `fn`
  (settling FEATURE_GAP §2 open question) so Go/Rust programmers feel at home; `fn` stays.
- Multi-statement closures: `map(xs, fn (v) { return v * 2; })` (superset of the current
  single-expression lambda), accepted opt-in.
- `with`-style resource scope as sugar over `defer` inside a block (`with f { … }`) — optional.
- Nicer identifier rules: allow trailing `?` for predicates (Rust) or keep `is` predicates;
  decide via corpus, keep backward-compatible.

### 11.2 Errors in the language

- `error` module with `message()`/`source()` chain (KIRN_PLAN §8) and `@discardable` on
  ignored `result`s as a _warning_ (ties to Phase 2).

### 11.3 Docs & teaching

- `kirn doc` already renders `##` docs; extend examples/ + a "Tour of Kirn" so newcomers learn
  conventions (Phase 3), patterns, and the lint/diagnostics UX. There's already
  `docs/index.md` tooling — publish `features` and `functions` reference sections.

### Exit criteria

- `fn` alias + multi-statement closures added without altering existing-file behavior (corpus
  green); brand-new examples demonstrate the friendlier surface; docs index regenerated via
  `kirn doc`.

---

## Phase 12 — Full Borrow Checker & Memory Safety v1 (Rust-grade, staged)

> **Status: COMPLETE (2026-12-03).** The strict checker now performs CFG-aware region
> inference over the complete supported MIR surface, including SSA liveness, branch/loop joins,
> field/index places, mutable aliasing, moves, closures, environments, aggregates, buckets,
> weak/heap allocation, and direct reference-parameter summaries. Unknown provenance entering
> from an external pointer boundary remains conservatively accepted by design; it is not treated
> as a proven local borrow.

**Goal:** graduate the conservative Phase-6.5 pass into a real ownership/move checker with
region inference — the "advanced like Rust" differentiator.

### 12.1 MIR (mid-level IR)

- Introduce a small SSA MIR (`src/mir/`) — the architecture the original plan always intended
  (`docs/KIRN_PLAN.md` §10.2, "arena arrive with MIR"). The AST stays the front-end surface;
  MIR is where borrowck + optimizations live.
- Move-liveness, domination, and region inference over MIR.

### 12.2 Borrowck rules

- `&`-borrow must not outlive the borrowed place (escape detection); `var` move-after-use
  errors; mutable aliasing `&mut` rules; `weak`/heap interplay documented.
- Errors land on the Phase-1 renderer with multi-span notes (borrow created here, used there).

### 12.3 Opt-in strictness

- Because Kirn is gradual (Phase 5), full borrowck is enforced under `--strict`/`@strict`
  (opt-in), while the conservative pass (6.5) stays default-on for safety baseline.

### Exit criteria

- A `tests/borrow/*.kn` corpus with positive (compiles) and negative (rejected with notes)
  cases; ASan-clean; runtime unaffected when not `--strict`.

**Progress checkpoint (2026-11-04):** `kirnc check --strict` now runs the verified HIR → MIR →
borrow-check pipeline and renders strict failures through the normal diagnostic renderer. MIR
borrow violations retain the borrow origin as a secondary note, and
`scripts/gates/12_borrow.sh` covers an in-scope positive borrow, call escape, move-after-`del`,
mutation-while-borrowed, return escape, and a non-strict runtime regression. The MIR checker now
conservatively rejects writes and moves through a borrowed local, releases a borrow when its final
owning local is deleted or overwritten, preserves aliased owners, and accepts incoming pointer
parameters whose local-borrow provenance is unknown. This was an incremental checkpoint toward
complete region inference. The field/index, closure/environment, aggregate, CFG-join, and loop
validation below supersede this checkpoint and close the full supported region-inference exit
criteria.
The checker now also preserves `&mut` through semantic and MIR types, lowers `&mut x`, and rejects
shared-over-mutable and mutable-over-any-active-borrow aliasing with origin notes.
Direct MIR calls now retain their resolved callee declaration, so a non-reference-returning
function with a declared `&mut` parameter can receive a scoped borrow; raw-pointer, indirect,
and reference-returning calls remain conservative escape points.
Direct reference parameters now receive a MIR escape summary: returning, forwarding to another
call, environment storage, and non-local storage mark the parameter as escaping, while local
copies and dereference-only bodies remain callable with a scoped borrow.
That summary now propagates through aggregate construction, indexing, and field projections, so a
callee cannot return a reference hidden inside `[p]` (or an equivalent aggregate) while being
classified as non-escaping; `negative_ref_aggregate_return.kn` covers this interprocedural case.
Mutable-reference writes now lower as an explicit MIR `DerefStore`; semantic checking rejects
writes through `&T`, the borrow checker permits them only through active `&mut` provenance, and
the interpreter executes the same lvalue operation.
Borrow regions now use CFG-aware local and SSA-value liveness: an owner is released after its
last derived-value use, while live aliases keep the region active. The borrow corpus distinguishes
valid post-last-use mutation from genuine overlapping shared/mutable borrows.
Expression `&x` now resolves to a shared `&T` reference, while `*T` remains the raw-pointer
surface; the call corpus covers non-escaping shared and mutable reference parameters separately
from escaping reference-returning calls.
Borrow provenance now also propagates through MIR aggregates, indexing, fields, casts, and phis,
so a container such as `[p]` cannot erase a local reference before a later escape check. `new T(...)`
is lowered as a `MakeStruct` plus constructor call, and the strict checker now rejects a proven local
borrow at that heap boundary; this applies equally to `weak` fields because weak ownership cannot
extend a stack place's lifetime. The focused `negative_weak_heap.kn` regression complements the
existing runtime weak-field locking/refcount tests.
Addressing a field now also retains its base-local place provenance, and member mutation lowers to
an explicit MIR `FieldStore`; `negative_field_alias.kn` verifies that `&pair.value` cannot be
invalidated by mutating `pair.value` while the borrow remains live.
Indexed places follow the same rule: list/tuple/dict mutation lowers to `IndexStore`, and
`negative_index_alias.kn` verifies that `&items[0]` cannot be invalidated by `items[0] = ...`.
The MIR verifier now computes reachable-block dominator sets and validates ordinary SSA uses and
phi operands on predecessor edges; its self-test includes a value defined on one branch and used
on the other. This makes the dominance invariant real rather than only documented in `mir.h`.
Reference-parameter escape summaries also treat `FieldStore`, `IndexStore`, and dereference stores
as capture edges; `negative_ref_field_store.kn` and `negative_ref_index_store.kn` prevent a callee
from hiding a caller's local borrow in an aggregate place.
CFG joins now preserve soundness when different incoming paths carry borrows from different local
places: the merged unknown-origin region conservatively protects every possible local instead of
matching no local. `negative_branch_join_alias.kn` covers mutation after such a branch join, and
the Phase-12 gate reports 28 passing checks. Loop/back-edge validation now covers both release after
the final derived use (`positive_loop_nll.kn`) and mutation before a later loop use
(`negative_loop_alias.kn`); the expanded strict gate reports 30 passing checks. The strict gate
also passes on the ASan build; the full 89-example ASan
corpus also passes with leak detection disabled because this sandbox runs under ptrace, while the
unmodified leak-detecting script remains an environment limitation rather than an application
sanitizer report. Borrow identities are now field-sensitive: `&pair.left` overlaps the same
field and its nested projections, but does not block `pair.right`; `positive_disjoint_fields.kn`
covers the accepted disjoint mutation and the expanded Phase-12 gate reports 31 passing checks.
The new field-sensitive positive and same-field negative cases also pass on ASan.
Constant index projections now receive the same treatment (`items[0]` does not overlap
`items[1]`), while dynamic indices remain conservative; `positive_disjoint_indices.kn` extends
the gate to 32 passing checks.
Closure capture now propagates local-borrow provenance through `CaptureRef` and rejects a
`MakeClosure` that would retain the borrowed place; `negative_closure_capture.kn` extends the
strict corpus to 33 passing checks.
Captured local slots are also tracked after closure creation, so a later `Store` cannot write a
new stack borrow into an existing environment; `negative_envstore_capture.kn` covers this delayed
environment escape and extends the gate to 34 passing checks.
Child-function `EnvStore` operations are now checked directly, preventing a closure from writing
a borrow of its own local into an outer environment; `negative_inner_envstore_escape.kn` extends
the gate to 39 passing checks.
`BucketPark` is now treated as another runtime-managed escape boundary; `negative_bucket_escape.kn`
extends the strict gate to 35 passing checks.
Reference-parameter escape summaries now also reject `CaptureRef`/`MakeClosure` paths, so a callee
cannot hide a caller's borrow in a nested closure while returning an owned value;
`negative_ref_closure_capture.kn` extends the gate to 36 passing checks.
The same reference-parameter summary now treats `BucketPark` as an escape, covered by
`negative_ref_bucket_escape.kn`, extending the gate to 37 passing checks.
Comprehension results now preserve borrow provenance through their generated aggregate operands;
`negative_comprehension_escape.kn` extends the gate to 38 passing checks.
The completed gate now reports **39 passed, 0 failed, 0 hung** (including the strict attribute
and non-strict runtime regression), and the focused strict borrow regression passes under ASan.
This closes the Phase-12 exit criteria without weakening the gradual-language default: strict
borrow checking remains opt-in through `--strict`/`@[strict]`.

---

## Phase 13 — Native JIT (optional, stretch) & compiler optimization passes

> **Status: COMPLETE (2026-12-03) for the supported native/VM tiers.** Kirn now has an
> opt-in bytecode quickening tier and a native machine-code JIT for a verified closed-integer
> subset, with conservative VM fallback and differential coverage. The MIR optimizer includes
> constant folding/propagation, DCE, CSE, identity simplification, inlining, LICM, branch/PHI
> cleanup, and aggregate escape analysis.

**Goal:** the last big performance lever — a JIT, plus a modern optimizer — both optional
because the AOT+VM hybrid already covers most needs.

### 13.1 JIT

- If targets demand it, add a lightweight **baseline JIT** over the VM's bytecode (method-JIT,
  tiered: interpret → profile → compile hot functions), following the
  interpreter→profile→compile→deopt flow described in the JIT literature. Use `MIR`-based
  lowering to machine code (or via emitted C++ → native, which we already have), avoiding a
  hard LLVM dependency now.
- Hot-path detection thresholds (call counts), inline caches (reuse Phase 4.2).

### 13.2 Optimizer passes

Constant folding/propagation, dead-code elimination, loop-invariant code motion, inlining of
`pub`/static small functions, and escape analysis to stack-allocate heap objects — all on MIR,
validated only under `--release`.

### Exit criteria

- Benchmarks show the JIT/`-O3` path ≥ 2× over the interpreter-embedded AOT for the hot suite;
  correctness differential against the unoptimized VM stays green.

**Progress checkpoint (2026-11-04):** `kirnc rt --opt` now runs an opt-in MIR constant-folding
pass for safe integer, floating-point, boolean, comparison, bitwise, and shift expressions. The
pass preserves source spans and CFG shape, compacts dense SSA value IDs after eliminating unused
side-effect-free scalar instructions, skips overflow and undefined divisions, and re-verifies
optimized MIR before dumping it. `tests/mir/optimizer.kn` and `scripts/gates/9_MIR.sh` verify that
default MIR remains unchanged while `--opt` folds constants and removes dead scalar operations.
The pass also folds conditional branches whose boolean condition is known, rebuilds successor
caches, and re-verifies the rewritten CFG; `tests/mir/optimizer_branch.kn` covers that path.
Constant propagation now reaches a fixed point across block order and folds trivial same-value
PHIs; `tests/mir/optimizer_phi.kn` covers the merge case.
Direct zero-argument calls to pure constant-returning functions are also folded conservatively;
`tests/mir/optimizer_call.kn` covers the interprocedural case.
The same evaluator now handles scalar arguments flowing through local stores and loads, with
`tests/mir/optimizer_call_args.kn` covering constant-call specialization.
Known conditional edges now prune unreachable blocks and reduce one-edge PHIs to same-typed
casts before DCE; the branch fixture verifies that dead-arm instructions are absent.
The VM now has an opt-in, thread-safe hot-path profile (`KIRN_VM_PROFILE=1` with
`KIRN_VM_HOT_THRESHOLD`) that reports deterministic function call counts; `tests/vm_parity/profile_hot.kn`
and gate 4 verify the profile source needed by a future tiered JIT.
With `KIRN_VM_JIT=1`, the same threshold now performs an opt-in baseline tier: hot VM functions
receive a cloned bytecode stream with generic arithmetic/comparison operations quickened to the
existing specialized opcodes; gate 4 verifies one hot function is quickened while the default VM
remains unchanged.
After publication, the quickened stream is read through an atomic shared-pointer snapshot, so hot
calls no longer reacquire the profiling mutex; the VM differential gate and benchmark harness cover
the lock-free steady state.
Named VM call sites also precompute their global function target; environment bindings are still
resolved first, so the cache removes repeated global lookup without changing shadowing semantics.
Struct and heap method dispatch now caches the resolved method and defining
environment by `{type, method}` after the first lookup, while retaining the existing
reverse-implementation precedence and dynamic fallback behavior.
`scripts/bench_linux.sh --runs 3` also passes and records a reference scalar AOT run in
`docs/BENCHMARKS.md` (Kirn 7.206 ms, Rust 7.933 ms, Go 13.476 ms in the recorded sample).
Those historical numbers are explicitly AOT evidence, not JIT evidence. Universal machine-code
JIT coverage remains outside the supported tier; the accepted closed-integer native-JIT subset,
optimizer, and VM tiering work are recorded separately below.
The benchmark harness now also measures the same `fib(20)` source as release/native Kirn,
bundled VM, and `KIRN_VM_JIT=1` VM modes; the 2026-12-03 three-run sample recorded 5.833 ms
release/native versus 762.101 ms bundled VM and 804.935 ms with quickening enabled, approximately
131x faster for the native scalar path. This proves
the current hot-suite comparison criterion for native AOT, while the quickening tier remains an
opt-in bytecode specialization rather than machine-code JIT compilation.
The opt-in `KIRN_VM_JIT_NATIVE=1` tier now compiles hot, closed integer VM functions to a small
position-independent shared object with the host `clang++`, loads the entry point with `dlopen`,
and executes recursive self-calls directly in generated machine code. Its accepted subset is
deliberately narrow (one integer parameter, integer locals/constants, checked add/sub/mul, integer
comparisons, branches, and self-recursion); overflow, dynamic calls, containers, and every other
unsupported operation deopt to the normal VM. `scripts/gates/4_vm_diff.sh` verifies this path with
`profile_hot.kn`, while the default VM and the existing bytecode quickening remain unchanged.
The native-JIT gate also covers branching recursion in `native_jit_fib.kn` (two self-call sites),
and the Linux benchmark harness now reports `KIRN_VM_JIT_NATIVE=1` separately. In the 2026-12-03
three-run sample, native JIT reduced `fib(20)` from 760.457 ms on the bundled VM to 258.381 ms
(approximately 2.9x), while release/native AOT remained 5.121 ms; these measurements are kept
separate because the JIT intentionally covers a narrower subset than the complete native backend.
The optional optimizer now also performs local common-subexpression elimination for pure scalar
MIR expressions before liveness DCE; `tests/mir/optimizer_cse.kn` and `scripts/gates/9_MIR.sh`
cover the pass while preserving the unoptimized dump.
The same pipeline now forwards conservative integer identity expressions (`x+0`, `x*1`, zero
shifts, and related bitwise identities); `tests/mir/optimizer_identity.kn` covers the rewrite.
Small pure direct scalar calls are now inlined after constant propagation, including their
alloca/store/load parameter plumbing; `tests/mir/optimizer_inline.kn` covers the non-constant
caller-parameter case.
caller-parameter case.
The optimizer also performs conservative LICM for non-trapping scalar constants and comparisons
when a natural loop has a unique preheader; `tests/mir/optimizer_licm.kn` covers the CFG-preserving
hoist.
The optimizer now runs a conservative aggregate escape analysis: constructor results used only by
direct scalar field access through a local are marked `stack-allocated` for backend stack lowering;
returns, calls, captures, aggregate propagation, and other stores remain heap-backed. The marker
is metadata-only until an aggregate-capable backend consumes it, and
`tests/mir/optimizer_escape.kn` plus gate 9 prove the positive and negative cases.
The native backend consumes the equivalent supported non-escaping struct case as an automatic C++
`Value` temporary; the MIR `stack-allocated` bit remains metadata for aggregate representations
that do not yet have a native lowering. Gate 4 reports the tree/VM/JIT differential corpus clean,
gate 9 reports **25 passed, 0 failed, 0 hung** over 218 lowered files, and the recorded native
JIT benchmark is approximately 2.9× faster than the bundled VM. Unsupported JIT operations
deopt to the VM by design, so this completion does not claim universal machine-code coverage.

**Phase 14 status: COMPLETE (2026-12-03).** All listed concurrency, memory, and GC exit
criteria are now covered by implementation, focused gates, and sanitizer runs. The evidence
below records the final state rather than treating the historical task list as unfinished.

Phase 14 progress: channel length now takes the same mutex as channel send/receive, removing
the unsynchronized `q.size()` read from the runtime; `tests/vm_parity/sync_m9.kn` covers the
locked snapshot after a worker sends and after a receive.
Channel sends now deep-snapshot mutable vector/map/heap payload graphs (preserving aliases and
cycles) while retaining shared channel/task/sync handles, so approved sendable containers do not
share mutable backing storage across workers; `sync_m9.kn` verifies post-send mutation isolation.
Task completion and one-time OS-thread joining now share `ThreadImpl`'s mutex: await/join copies
the published outcome only after completion, while the actual `std::thread::join` happens outside
the lock. This makes repeated concurrent awaits safe without blocking task completion; scheduler
tasks remain separate from explicit `WaitGroup.go` OS threads during shutdown.
The sync surface now derives `Mutex.locked()` from the mutex itself rather than racy shadow
bookkeeping; `Once` waits for its selected callback before returning to peers; and floating
`Atomic` swap/add/CAS use atomic exchange/CAS operations. `sync_m9.kn` exercises concurrent Once
and floating-atomic updates through `WaitGroup.go`.
`repr` now has an explicit 128-level depth cap in addition to identity-based cycle detection;
`tests/vm_parity/repr_depth.kn` verifies a 256-level acyclic list renders safely with truncation.
The local TSan corpus (`scripts/tsanall.sh`) passed all 91 examples with no race or lock-order
reports, including `91_10k_crawler.kn`; the dedicated `sync_m9.kn` fixture also passes under TSan.
The compile-time sendability checker now has a dedicated negative regression for references
crossing `spawn`: `tests/negative/n23_spawn_reference.kn` is included in gate 3, which reports
23 passing diagnostics and prevents thread-foreign borrows from entering the worker runtime.
Task awaits now use the task condition variable with a `done || aborted` predicate instead of a
1 ms polling timeout; abort and select-loser paths notify that condition variable. TaskSet,
sync, crawler, and the rebuilt 91-example TSan corpus remain green after the change.
With `--gc`, cycle collection now also runs after a coarse allocation threshold (256 heap
allocations), serialized by the interpreter's GC mutex so concurrent workers cannot overlap graph
scans. Explicit `gc_collect()` remains supported. `tests/vm_parity/gc_periodic.kn` and
`scripts/gates/14_gc.sh` verify that collection occurs before the final explicit call while the
existing `90_gc_cycle.kn` fixture continues to exercise explicit reclamation.

---

## Phase 14 — Concurrency, Memory & GC (Go-grade goroutines/recovery)

**Goal:** make the Go-inspired concurrency actually safe and scalable, plus a real GC story.

### 14.1 Data-race safety

- Fix the documented **unsynchronized shared globals** (`runtime.h` note; `spawn` shared
  `EnvS`). Introduce a Go-like scheduler for `spawn`/`chan`/`select` (KIRN_PLAN §7):
  - Replace the 1 ms busy-poll `select` (`runtime.cpp:3582`) with condvar-driven readiness.
  - **Sendability checker** (`isSendable`, exists in `checker.h`) enforced at compile time for
    `spawn` payloads → no shared mutable globals across threads unless via `chan`/`sync`.
  - Worker pool / M:N scheduler; cap threads to cores; structured concurrency groups (Go
    `errgroup`-style).
- `sync` module: `mutex`, `rwlock`, `once`, `barrier`, `atomic` (FEATURE_GAP §3.5).

### 14.2 GC / memory

- Continue refcount + `weak` (cycles already breakable) but add:
  - `repr`/`toStr` **depth + cycle guards** (fixes the current stack-overflow latent bug on
    self-referential data — Phase 1-adjacent but firmed up here).
  - Periodic/ephemeron-aware cycle collection for `new`/`box` heap, or a precise-enough tracing
    GC under `--gc` — decide by benchmark, keep `weak` semantics stable (examples 27/28).

### Exit criteria

- A 10k-task web-crawler demo (KIRN_PLAN Phase-4 goal) runs ASan-clean with no data-race reports;
  `.github/workflows/ci.yml` runs the `build-tsan` corpus job through `scripts/tsanall.sh`.
- `repr` of self-referential data terminates; cycle collection frees objects under `--gc`.
- `sync`/`atomic` tests green; select is condvar-driven (no busy-poll).

**Completion evidence (2026-12-03):** `scripts/gates/4_vm_diff.sh` reports 122 passing cases,
`scripts/gates/3_negative.sh` reports 23 passing diagnostics, `scripts/gates/14_gc.sh` reports
2 passing checks, `scripts/tsanall.sh` reports all 91 examples clean, and the focused ASan
10k-crawler plus periodic-GC runs complete without sanitizer diagnostics. The Phase-14 work
landed incrementally in commits `2ad5660`, `a95688f`, and `4af1fe5` (along with the earlier
concurrency/sync commits); no known Phase-14 exit criterion remains open.

---

### Phase 15 progress checkpoint (2026-12-02)

The published `.pat` path now has artifact-integrity verification: `kirn publish`
writes a canonical dependency-free SHA-256 sidecar plus deterministic
`kirn.package.v1` metadata, and installing a `.pat` requires a valid adjacent
sidecar before unpacking. Mismatches report both expected and actual digests.
The package gate exercises publish → install → consume and rejects a byte-
tampered artifact (`4 passed`).
Direct `kirn build pat` artifacts now receive the same sidecar at the CLI
boundary; a focused build → install test passes, and the package gate remains
green at `9 passed`.
Registry lookup also accepts `KIRN_REGISTRY` as either a local `registry.toml`
path or a remote registry endpoint, while the default registry keeps its
offline cache fallback. The package gate resolves a local registry entry
(`5 passed`).
`KIRN_PUBLISH_DIR` now provides a filesystem private-registry target: publish
copies the artifact, checksum, and metadata and updates `registry.toml` with
the package version and digest; the gate validates those registry outputs.
Installing a `.pat` now also records a `source = "pat"` lock entry with its
version and 64-character checksum; the package gate asserts that provenance.
Bare-name installs now prefer a matching artifact from a local registry index,
verify its sidecar, unpack it, and record the same lock provenance; Git `repo`
resolution remains the fallback for remote indexes.
Published metadata now also records the resolved `entry_point` and emits
declared dependency specifications in deterministic TOML when present.
The same gate now covers the CJE application stages (`kirn build`, `kirn test .`,
and `kirn bench . 1`) before runtime consumption; the complete gate reports
`8 passed`. Registry browsing now uses the same `KIRN_REGISTRY` source as
installation; the complete package/CJE gate reports `9 passed`.

Release/CI workflows were hardened with immutable action pins, explicit current
runner labels, least-privilege top-level permissions, checkout credential
removal, job timeouts, native Linux ARM release builds, and OIDC-separated PyPI
publication. YAML parsing and the bundled strict/deep workflow lint pass with
zero errors; local `actionlint` and `zizmor` are unavailable, and no GitHub
runner execution has been claimed.
Dependabot’s weekly grouped action updates and `.github/zizmor.yml` hash-pin
policy are now present and parse successfully.
The release job now emits and verifies `SHA256SUMS`, retains the installer’s
`checksums.txt` compatibility alias, and requests artifact provenance
attestation with `actions/attest`. The checksum block was executed locally for
both valid and tampered inputs; tampering was rejected.
The package manifest now round-trips optional `[features]` groups and
`[entry_points]` declarations, and `kirn publish` carries both sections into
deterministic `kirn.package.v1` metadata. The cross-platform CJE harness asserts
that metadata survives publication while the existing package gate continues
to cover checksum rejection and private-registry installation.
Registry dependency constraints now enforce exact, wildcard, comparison, caret,
tilde, and comma-conjunction semver ranges against the registry's advertised
version before any Git fallback is attempted; the CJE harness covers rejection
of a non-matching range.
Filesystem private registries now advertise the package entry point and feature
names directly in `registry.toml`, in addition to the richer adjacent metadata
sidecar; the package gate verifies the index field.

## Phase 15 — Ecosystem & Release (v1.0 path)

**Status: IN PROGRESS.** The package workflow is implemented and the Linux CJE gate now
passes `kirn new → build → test → bench → publish → install → consume`, including
deterministic metadata, entry points, private-registry resolution, checksum verification,
and tamper rejection. The CJE consumer now resolves a bare dependency through the private
registry with `kirn add` before building, rather than only installing a direct artifact.
The CI definition includes the same CJE harness on Ubuntu, macOS,
and Windows. The phase remains open until hosted runs prove all three platforms and the
adoption milestone (25+ real external projects) is evidenced. `scripts/adoption_audit.py`
and `docs/ADOPTION.md` define and report that evidence without counting internal fixtures or
duplicate Kirn checkouts.

**Goal:** the "more and more important and useful thing" — real adoption infrastructure.

### Audit (2026-12-07) — adoption milestone remains open

`python3 scripts/adoption_audit.py --json --kirn ./build/kirn /home/rkriad585/Projects`
found **0 independent projects / 25 required**. Internal examples, tests, and duplicate Kirn
checkouts were correctly excluded. The CJE package workflow is verified separately by CTest, but
the 25-project adoption criterion has no evidence yet and remains intentionally unmet.

### 15.1 Package ecosystem hardening

- `kirn publish` (or extend `build lib`) → publish `.pat` + registry metadata to the
  Pats registry. Registry schema evolution (semver ranges, features,
  `entry_points`-style advertised commands, `pin.kn` init).
- Signature/checksum verification on install; private registries.

### 15.2 Docs, tests, CI, releases

- Coverage: golden diagnostics, lint, VM-vs-treewalk differential, borrow, conventions,
  concurrency/TSan, cross-build matrix.
- Release automation: GitHub Actions producing the Phase-10 installers + `SHA256SUMS` +
  SLSA provenance (already scaffolded in `.github/workflows/generator-generic-ossf-slsa3-*`).
- Website + book + `--version`/changelog governance; 25+ real external projects → v1.0.

### Exit criteria

- Full CJE: `kirn new → add deps → build → test → bench → publish` end-to-end, documented and
  exercised in CI on win/linux/mac via `scripts/cje_smoke.py` and the `cje` matrix job.

The shipped package artifact is `.pat` (not the historical `.kirnlib` name). The CJE harness
creates a Pat, publishes it with checksum/metadata and a private registry index, creates a
consumer app, installs the artifact, then runs build, test, bench, and runtime consumption on
Linux, macOS, and Windows CI runners.

---

## Roadmap Summary (dependencies)

```
Phase 1 (diagnostics) ──► Phase 2 (lints/warnings/stack) ──► Phase 9 (fmt/repl/check/lsp)
        │                              │                              ▲
Phase 3 (conventions) ────────────────┘                              │
Phase 4 (bytecode VM) ──► Phase 5 (dynamic/any/reflect) ──► Phase 6 (types) ──► Phase 7 (stdlib)
        │                        │                                │
Phase 9/10 (toolchain/cross) ◄───┘                                Phase 8 (bench/AOT)
        │
Phase 12 (MIR + borrowck) ──► Phase 13 (JIT/optimizer)
Phase 14 (concurrency/GC)
Phase 15 (ecosystem/release)
```

**Suggested order of execution for a solo dev** (value first): 1 → 2 → 3 → 4 → 9 (fmt,
repl, check) → 10 → 5 → 6 → 7 → 8 → 14 → 11 → 12 → 13 → 15.

**Suggested order for maximum user-visible benefit quickly:** 1 (diagnostics) → 3 (conventions)
→ 2 (warnings/lints) → 9 (fmt/repl/check) → 4 (VM) → 7 (stdlib) → 10 (cross-build).

---

## Appendix A — Evidence base (file:line)

- Diagnostics minimalism: `src/support/diag.h:9-26` (`Diag{line,col,message}` only).
- Compile-error format `printDiags`: `tools/kirn.cpp:409-413`.
- Runtime panic channel `panicHere`/`PanicSignal`: `src/interp/runtime.h:44-47`,
  `src/interp/runtime.cpp:31` (80 sites); `(void)`-cast locations:
  `runtime.cpp:1759, 2791, 3244`.
- No stack trace / call stack: `src/interp/runtime.h:54-158` (class has none).
- `repr`/`toStr` no limits & infinite-recursion bug: `src/interp/runtime.cpp:204-309`,
  `value.h:149-159`.
- Threading / select busy-poll / unsynchronized globals: `runtime.cpp:3520-3584, 3444-3518`,
  `runtime.h:22-38, 77-81`.
- Method-lookup linear rescan: `runtime.cpp:1895-1913`.
- `for` copies iterables: `runtime.cpp:2847`.
- CLI dispatch chain: `tools/kirn.cpp:2845-2939`; missing `fmt/repl/check/lsp` (only planned
  in `docs/KIRN_PLAN.md:732-740`).
- Cross-build matrix + toolchain resolution: `tools/kirn.cpp:1785, 1814, 1842`.
- CMake targets + warnings: `CMakeLists.txt`; CI: `.github/workflows/ci.yml`.
- Test harness: `scripts/runall.ps1` only; negatives unwired; no CTest.
- Reference language sources surveyed: `C:\Users\rkriad585\Projects\go-rust-source-code`
  (`go-master`, `rust-main`).

## Appendix B — Research references (web)

- Clippy lint categories (correctness/suspicious/style/complexity/perf/pedantic) —
  `doc.rust-lang.org/stable/clippy`, `rust-lang.github.io/rust-clippy`.
- rustc diagnostics (Span, caret, help:, fix-its, `--error-format json`) —
  `rustc-dev-guide.rust-lang.org/diagnostics.html`.
- GCC diagnostics formatting (color, caret, labels, `-fdiagnostics-*`) —
  `gcc.gnu.org/onlinedocs/GCC`.
- Python `__main__.py` / `__init__.py` conventions —
  `docs.python.org/3/library/__main__.html`, `realpython.com/python-init-py`.
- Dynamic languages / reflection / duck typing — Wikipedia "Dynamic programming language",
  "Reflective programming".
- Bytecode-VM-vs-AST-interpreter performance — "AST vs. Bytecode: Interpreters in the Age of
  Meta-Compilation" (OOPSLA 2023), "Benchmarking a Bytecode VM".
- Cross-compilation with zig — `rust-cross/cargo-zigbuild`, `waveletsolutions/cargo-forge`,
  `xmake-io/xmake` (cross-platform build + package + cache).
- Modern Java — records, sealed classes, pattern matching, `switch` exhaustiveness
  (`docs.oracle.com`, javapro.io).

Note: `PLAN.md` intentionally leaves a few naming choices open (Phase 3 files, `fn` alias,
`--gc`) as _decision points_ to be ratified against the reference source and corpus before
implementation — the plan is choice-bearing, not rigid.
