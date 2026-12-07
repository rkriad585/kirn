if exists('b:did_indent') | finish | endif
let b:did_indent = 1
setlocal indentexpr=GetKirnIndent()
setlocal indentkeys=o,O,*<Return>,0},0]
function! GetKirnIndent() abort
  let l:line = getline(v:lnum - 1)
  let l:indent = indent(v:lnum - 1)
  if l:line =~ '{\s*$' | let l:indent += shiftwidth() | endif
  if getline(v:lnum) =~ '^\s*[}\]]' | let l:indent -= shiftwidth() | endif
  return max([l:indent, 0])
endfunction
