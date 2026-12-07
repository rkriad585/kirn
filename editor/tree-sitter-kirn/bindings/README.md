# Generated-language bindings

`src/parser.c` is the generated Tree-sitter parser. The language bindings in
this directory are deliberately thin adapters around the generated
`tree_sitter_kirn()` C ABI, so hosts do not maintain a second grammar.

The adapters are kept source-compatible with the standard Tree-sitter Node,
Rust, and Swift package layouts. Regenerate `src/` after changing
`grammar.js`, then rebuild the host package; no binding contains grammar
logic.
