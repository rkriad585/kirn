# Kirn VS Code client

The extension registers `.kn` files, the bundled TextMate grammar, bracket and
comment behavior, and the `kirn lsp --stdio` client. It requires the `kirn`
driver on `PATH`; the extension intentionally does not add another executable.

Run `npm install` in this directory, package it with `vsce`, and install the
resulting extension. It starts the shared toolchain with `kirn lsp --stdio`.

The grammar is generated from the repository syntax contract. From the Kirn
repository root, run `node editor/tools/generate.mjs` after lexer or grammar
changes, and `node editor/test/run.mjs` to verify generated-artifact freshness.
