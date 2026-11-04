#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" <<'PY'
import json, subprocess, sys

def frame(x):
    b = json.dumps(x, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(b) + b

source = '''fn target() -> none { print(1); }
fn main() -> none {
    var text = "target target"; # target in a comment
    target();
}
'''
uri = "file:///phase4-token-navigation.kn"
req = b"".join([
    frame({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}),
    frame({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":uri,"text":source}}}),
    frame({"jsonrpc":"2.0","id":2,"method":"textDocument/references","params":{"textDocument":{"uri":uri},"position":{"line":3,"character":4}}}),
    frame({"jsonrpc":"2.0","id":3,"method":"textDocument/rename","params":{"textDocument":{"uri":uri},"position":{"line":3,"character":4},"newName":"renamed"}}),
    frame({"jsonrpc":"2.0","id":4,"method":"textDocument/documentSymbol","params":{"textDocument":{"uri":uri}}}),
    frame({"jsonrpc":"2.0","id":5,"method":"shutdown"}),
    frame({"jsonrpc":"2.0","method":"exit"}),
])
p = subprocess.run([sys.argv[1], "lsp"], input=req, stdout=subprocess.PIPE, check=False)
data, out = p.stdout, {}
while data:
    h, data = data.split(b"\r\n\r\n", 1)
    n = int(next(x.split(b":", 1)[1] for x in h.split(b"\r\n") if x.lower().startswith(b"content-length:")))
    m = json.loads(data[:n]); data = data[n:]
    if "id" in m: out[m["id"]] = m

# The declaration and call are the only syntax identifiers named target.
assert len(out[2]["result"]) == 2, out[2]
assert len(out[3]["result"]["changes"][uri]) == 2, out[3]
assert {s["name"] for s in out[4]["result"]} == {"target", "main", "text"}, out[4]
print("lsp navigation: lexer excludes strings/comments passed")
PY
