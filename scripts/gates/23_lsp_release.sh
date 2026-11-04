#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
version="$($root/build/kirn lsp --version)"
test "$version" = "kirn lsp 0.0.1-b3"
$root/build/kirn lsp --help | grep -F -- '--stdio'
test -f "$root/editors/neovim/kirn.lua"
test -f "$root/editors/vim/kirn.vim"
test -f "$root/editors/helix/languages.toml"
test -f "$root/editors/zed/kirn.json"
test -f "$root/editors/emacs/kirn-eglot.el"
test -f "$root/editors/vscode/package.json"
test -f "$root/editors/vscode/extension.js"
python3 -m json.tool "$root/editors/zed/kirn.json" >/dev/null
python3 -m json.tool "$root/editors/vscode/package.json" >/dev/null
echo "lsp phase 9: release/client contract passed"
