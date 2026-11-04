;;; Kirn LSP configuration for Eglot.
(add-to-list 'eglot-server-programs
             '(kirn-mode . ("kirn" "lsp" "--stdio")))
(add-to-list 'auto-mode-alist '("\\.kn\\'" . kirn-mode))
