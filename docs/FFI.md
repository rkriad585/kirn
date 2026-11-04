# Kirn foreign-function interface

Kirn uses typed C-ABI declarations for C, C++, Rust, and Go, and an embedded or
subprocess adapter for Python and Ruby. Foreign code is trusted by default and
runs with the same privileges as the Kirn process.

## Declarations

Language-qualified attributes are required:

```kirn
use import c:math_util;

@[extern("math_util", "kirn_add")]
extern fn add(a: i64, b: i64) -> i64;

@[embed(python)]
extern fn py_add(a: i64, b: i64) -> i64;

@[subprocess(go)]
extern fn isolated_add(a: i64, b: i64) -> i64;
```

The old unqualified forms (`@embed`, `@subprocess`, and `@extern`) are rejected.
Callbacks must be explicitly declared with `@[cb]`:

```kirn
@[cb]
fn compare(a: i64, b: i64) -> i64 { return a - b; }
```

## Toolchain checks

Run this before diagnosing a foreign build:

```sh
kirn ffi --doctor
```

The doctor reports Kirn, the standard library, C/C++ compilers, `rustc`, Go,
Python, and Ruby. Missing optional tools do not prevent programs that do not
use the corresponding language.

## Linux

Typical Debian/Ubuntu prerequisites:

```sh
sudo apt install build-essential rustc cargo golang python3 python3-dev ruby ruby-dev
```

The dynamic loader searches the generated foreign artifact and the normal
system library paths. Set `KIRN_LIBS` to a colon-separated allow-list of trusted
library roots when native loading must be restricted. Set `KIRN_FFI_JOBS=1` for
serial foreign loading; larger positive values cap concurrent compiled-language
preloads.

Python and Ruby embedding use their development shared libraries. If discovery
cannot find them, set `KIRN_PYTHON_LIB` or `KIRN_RUBY_LIB` to the absolute shared
library path. Compiler overrides are `KIRN_CC`, `KIRN_CXX`, `KIRN_RUSTC`, and
`KIRN_GO`.

## macOS

Install the Apple command-line tools and the foreign toolchains, for example:

```sh
xcode-select --install
brew install rust go python ruby
```

Use the same compiler and loader overrides as Linux. Homebrew installs may use
versioned `.dylib` paths, so `KIRN_PYTHON_LIB` and `KIRN_RUBY_LIB` are useful when
embedding is not found automatically. Native artifacts use `.dylib`; Go
`c-shared` embedding is supported on macOS, while subprocess mode remains the
portable fallback.

## Windows

Install Visual Studio Build Tools with the **Desktop development with C++**
workload, then install Rust through `rustup`, Go, Python, and RubyInstaller.
Run Kirn from a shell where the compiler tools are on `PATH` (or from a
Developer PowerShell for the MSVC toolchain).

Compiler and runtime overrides are:

```powershell
$env:KIRN_CC = "cl"
$env:KIRN_CXX = "cl"
$env:KIRN_RUSTC = "rustc"
$env:KIRN_GO = "go"
$env:KIRN_PYTHON = "python"
$env:KIRN_RUBY = "ruby"
$env:KIRN_PYTHON_LIB = "C:\Python312\python312.dll"
$env:KIRN_RUBY_LIB = "C:\Ruby33\bin\x64-msvcrt-ruby330.dll"
```

Windows native artifacts are `.dll` files. Go `c-shared` embedding is not used
for the Windows path because a second Go runtime in one process is unsupported;
use `@[subprocess(go)]` there. Python and Ruby subprocess declarations are also
the safest choice when their embedding DLLs are unavailable.

## Sandbox mode

```sh
kirn run --ffi-sandbox app.kn
```

Sandbox mode rejects native and in-process embedding. Python, Ruby, and Go may
still run through an explicit language-qualified subprocess declaration. Native
library roots can additionally be restricted with `KIRN_LIBS`.

## Performance and cache

`kirn bench file.kn` measures a checked-in benchmark without process-start noise.
Foreign artifacts are content-addressed under `.kirn-ffi-cache/`; source,
compiler, target, flags, compiler version, and local header dependencies are
validated before reuse. Set `KIRN_NO_CACHE=1` when deliberately testing a clean
build.
