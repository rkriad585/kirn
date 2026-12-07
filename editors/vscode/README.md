# Kirn VS Code client

The extension registers `.kn` files, the bundled TextMate grammar, bracket and
comment behavior, and the `kirn lsp --stdio` client. It requires the `kirn`
driver on `PATH`; the extension intentionally does not add another executable.

Run `npm install` in this directory, package it with `vsce`, and install the
resulting extension. It starts the shared toolchain with `kirn lsp --stdio`.
