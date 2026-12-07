# Kirn editor support

All Kirn files use the `.kn` suffix, the `source.kirn` scope, and `#` line
comments. The shared lexical contract lives in
[`editor/kirn-syntax/spec/kirn.json`](../editor/kirn-syntax/spec/kirn.json).
Regenerate the VS Code/Vim artifacts with:

```sh
node editor/tools/generate.mjs
node editor/tools/generate.mjs --check
```

## Integrations

| Editor | Install/use | Semantic features |
| --- | --- | --- |
| VS Code | Open `editors/vscode/`; use `kirn lsp --stdio` | TextMate, LSP, display-only DAP |
| Vim/Neovim | Add `editors/vim/` and `editors/neovim/kirn.lua` to runtime config | Regex or Tree-sitter, LSP |
| Zed | Install `editor/zed/` as the Kirn extension | Tree-sitter, LSP |
| Helix | Copy `editors/helix/` into the Helix runtime | Tree-sitter, LSP |
| Micro | Copy `editor/micro/syntax/kirn.yaml` into Micro config | Regex highlighting |
| Web | Register `editor/highlightjs/kirn.js` with highlight.js | Regex highlighting |
| JetBrains | Install `editor/jetbrains/` as a TextMate bundle | TextMate; Grammar-Kit staged in `editor/jetbrains-kirn-plugin/` |

## LSP and DAP

Start the native server with `kirn lsp --stdio`. It supplies compiler
diagnostics, hover, completion, navigation, rename, symbols, formatting,
semantic tokens, code actions, and inlay hints. The DAP adapter in
`editor/kirn-dap/` implements lifecycle and source breakpoint metadata. The
current VM has no cooperative pause hook, so DAP breakpoints are display-only;
it never fabricates stopped frames or locals.

## Scope vocabulary

Shared layers use `keyword`, `type`, `variable`, `property`, `string`, `number`,
`comment`, `constant`, and `embedded` scopes. Known Kirn types are enumerated;
arbitrary PascalCase identifiers are not treated as types by highlight.js.
