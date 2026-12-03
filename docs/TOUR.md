# A Tour of Kirn

Kirn is a typed language with a small, readable surface and a practical
one-command toolchain. Start with the executable examples:

```sh
kirn run examples/01_hello.kn
kirn run examples/93_ergonomics.kn
```

## Functions and closures

Functions use `fn`, and a block closure has the same shape as a small local
function. This makes higher-order code readable without introducing a second
closure grammar:

```kirn
doubled = nums.map(fn (n) -> Int {
    value = n * 2;
    return value;
});
```

Expression lambdas remain useful for one-liners:

```kirn
squares = nums.map((n) => n * n);
```

## Results and errors

Fallible functions return `result[T]`; `?` propagates an error, while `match`
keeps success and failure visible at the call site. `pat.error` adds context and
preserves the source chain:

```kirn
fn load() -> result[Str] {
    return read_setting("missing").context("loading")?;
}
```

Use `error.chain(e)`, `error.root_cause(e)`, and `error.source(e)` when a
program needs structured diagnostics rather than only display text.

## Project workflow

```sh
kirn new demo
cd demo
kirn fmt -w
kirn check code/main.kn
kirn test
kirn build --release
```

`kirn fmt --check` is suitable for CI; `kirn lint` adds warnings and fix-it
diagnostics. The numbered files in [`examples/`](../examples/) are the
regression corpus and the best reference for the complete language surface.
