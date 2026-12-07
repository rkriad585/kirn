# tree-sitter-kirn

The shared structural grammar for Kirn editor integrations. It follows
`grammar/kirn.ebnf` and keeps the language's brace-delimited blocks, semicolon
terminators, longest-match operators, literals, and f-string interpolations.

Generate and run the corpus tests with the repository's `tree-sitter` CLI:

```sh
cd editor/tree-sitter-kirn
tree-sitter generate
tree-sitter test
```

The grammar and queries are consumed by Neovim, Zed, Helix, and other
tree-sitter hosts. No separate Kirn executable is introduced.
