-- Kirn LSP configuration. The server is exposed through the main two-binary
-- toolchain; no separate kirn-lsp executable is required.
local lspconfig = require('lspconfig')
local configs = require('lspconfig.configs')
local util = require('lspconfig.util')

if not configs.kirn then
  configs.kirn = {
    default_config = {
      cmd = { 'kirn', 'lsp', '--stdio' },
      filetypes = { 'kirn' },
      root_dir = util.root_pattern('kirn.toml', 'code/main.kn', 'main.kn'),
      settings = { kirn = { lint = {} } },
    },
  }
end
lspconfig.kirn.setup({})
vim.filetype.add({ extension = { kn = 'kirn' } })
