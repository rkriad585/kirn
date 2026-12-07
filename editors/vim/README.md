# Kirn Vim support

Add `editors/vim` to Vim's `runtimepath`, or copy its `ftdetect`, `syntax`,
`indent`, and `ftplugin` directories into a Vim package. `.kn` files then use
the generated Kirn syntax and brace-based indentation. Regenerate from the
repository root with `node editor/tools/generate.mjs`.
