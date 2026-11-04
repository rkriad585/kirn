# Kirn language server

Kirn's language server is part of the main toolchain. The supported command is:

```sh
kirn lsp --stdio
```

There is intentionally no third `kirn-lsp` executable. This keeps the server
and compiler on the same version and lets package managers install only `kirn`
and `kirnc`.

The server supports JSON-RPC/LSP over framed stdio, diagnostics, lint settings,
completion, hover, signature help, navigation, rename, semantic tokens, inlay
hints, formatting, code actions, stdlib indexing, workspace symbols, and
cross-file dependency invalidation.

Editor starter configurations are in `editors/` for Neovim, Vim, Helix, Zed,
and Emacs/Eglot. The only client command they need is `kirn lsp --stdio`.

For troubleshooting, write a framed traffic log without contaminating stdout:

```sh
kirn lsp --stdio --log=/tmp/kirn-lsp.log
```

The protocol version can be checked with:

```sh
kirn lsp --version
```
