" Kirn LSP (vim-lsp)
if exists('*lsp#register_server')
  augroup kirn_lsp
    autocmd!
    autocmd FileType kirn call lsp#register_server({
          \ 'name': 'kirn',
          \ 'cmd': {server_info->['kirn', 'lsp', '--stdio']},
          \ 'allowlist': ['kirn'],
          \ })
  augroup END
endif
