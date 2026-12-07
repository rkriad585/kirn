# Editor release checklist

1. Update `.version`, `package.json`, and syntax package metadata together.
2. Run `node editor/tools/generate.mjs --check` and `node editor/test/run.mjs`.
3. Run Tree-sitter plus the `examples/`, `stdlib/`, and `tests/` rosetta
   comparison against `build/kirnparse`.
4. Run compiler/LSP gates, the DAP smoke test, and `git diff --check`.
5. Build release artifacts in dependency order: syntax, Tree-sitter, editors,
   then `kirn-lsp`.
6. Publish only from a tagged commit; marketplace credentials stay out of git.
7. Attach checksums and the generated artifact manifest to the GitHub release.
