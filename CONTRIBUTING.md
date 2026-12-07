# Contributing to Kirn

Kirn is a Windows-first, C++20 compiled language. Anything you commit must keep
the harnesses green at every phase.

## Environment

- Windows + PowerShell 5.1 + Visual Studio (MSVC) + CMake + NMake.
- **No POSIX/Bash assumptions**; the harnesses are PowerShell (`runall.ps1`,
  `types.ps1`, `negative.ps1`, `vm_diff.ps1`, `conventions`) plus the parser
  tools built into `build\` (single-config NMake: exes live at `build\*.exe`,
  **not** `build\Debug\`).

## Build

```powershell
cmake -S . -B build
cmake --build build                 # NMake single-config; exes in build\
```

Release build for benchmarks:

```powershell
cmake -S . -B build-rel -DCMAKE_BUILD_TYPE=Release
cmake --build build-rel
```

ASan tree (must be configured separately):

```powershell
cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DKIRN_ASAN=ON
cmake --build build-asan
```

## Verify (the gate — must be green before you commit)

```powershell
powershell -NoProfile -File scripts\runall.ps1          # examples corpus
powershell -NoProfile -File scripts\types.ps1           # type-checks (13)
powershell -NoProfile -File scripts\negative.ps1        # must-reject cases (18)
powershell -NoProfile -File scripts\vm_diff.ps1         # Kirn VM parity (vm_*)
# conventions (including line-ending + final-newline checks):
powershell -NoProfile -File tests\conventions\run.ps1
```

> Note: `scripts\runall.ps1 -Runner`, `scripts\types.ps1 -Check/-Run`, and
> `scripts\negative.ps1 -Runner` accept the exe path explicitly; the defaults
> resolve to the `build\` (then `build\Debug\`) layout above.

## Line endings (repo policy — non-negotiable)

- **LF everywhere**, UTF-8 no BOM, final newline, no trailing whitespace. See
  `.gitattributes` (`* text=auto eol=lf`), `.editorconfig`, `.prettierrc`.
- `core.autocrlf` is **off** for this repo — git performs no auto-conversion and
  emits no LF/CRLF warnings. Editors (VSCode, nvim, prettier) are configured to
  write LF.
- Repo-scoped conventions files map to the same rule:
  - `.kn`/C++ = 4-space indent; `.yml/.yaml/.json/.toml` = 2-space; LF.
- Do **not** add CRLF anywhere; do **not** re-enable autocrlf.

## Commit conventions

- Conventional Commits, enforced optionally via `commitlint.config.cjs`
  (type list: `meta, scripts, rename, tools, examples, docs, tests, stdlib,
gitignore, build, chore, fix, refactor, style, perf, CI`... scope optional,
  e.g. `stdlib(os): add chdir`).
- One commit per cohesive phase/change; reference the plan phase in the body
  when the change implements a plan row (e.g. `feat(phase3): ...`).
- Keep the tree green at every commit (run the 5 gates above).

## Testing

- New language/compiler behavior starts from `docs/KIRN_PLAN.md` and
  `grammar/kirn.ebnf`; corpus examples live in `examples/`, negative cases in
  `tests/negative/`, type cases in `tests/types/`, vm-parity cases in
  `tests/vm_diff/`, and convention checks in `tests/conventions/`.
- Each change that touches the corpus or grammar must be verified by the
  matching harness (see "Verify" above) and left green before commit.

## Editor tooling

Editor integrations are generated from `editor/kirn-syntax/spec/kirn.json`.
When changing keywords, operators, punctuation, or known types, run:

```sh
bash scripts/editor_release_check.sh
```

For Tree-sitter changes, also run `tree-sitter test` from
`editor/tree-sitter-kirn/` and compare the `examples/`, `stdlib/`, and `tests/`
corpora with `build/kirnparse`. Keep editor scopes at `source.kirn`; do not add
a per-editor keyword fork. See `docs/editor-support.md` and
`docs/editor-release-checklist.md` for install and release details.

## Code of Conduct

By participating you agree to abide by the
[CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md).

## Security

Vulnerabilities: see [SECURITY.md](SECURITY.md). For run-of-the-mill bugs, open
an issue rather than a security report.
