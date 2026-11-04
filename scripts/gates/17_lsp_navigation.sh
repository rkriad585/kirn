#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" <<'PY'
import json, subprocess, sys

def frame(x):
    b = json.dumps(x, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(b) + b

source = "fn add(a: Int) -> Int { return a; }\nvar x = add(1);\n"
uri = "file:///phase4.kn"
req = b"".join([
    frame({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}),
    frame({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":uri,"text":source}}}),
    frame({"jsonrpc":"2.0","id":2,"method":"textDocument/definition","params":{"textDocument":{"uri":uri},"position":{"line":1,"character":9}}}),
    frame({"jsonrpc":"2.0","id":3,"method":"textDocument/references","params":{"textDocument":{"uri":uri},"position":{"line":1,"character":9}}}),
    frame({"jsonrpc":"2.0","id":4,"method":"textDocument/rename","params":{"textDocument":{"uri":uri},"position":{"line":1,"character":9},"newName":"sum"}}),
    frame({"jsonrpc":"2.0","id":5,"method":"textDocument/documentSymbol","params":{"textDocument":{"uri":uri}}}),
    frame({"jsonrpc":"2.0","id":6,"method":"shutdown"}),
    frame({"jsonrpc":"2.0","method":"exit"}),
])
p = subprocess.run([sys.argv[1], "lsp"], input=req, stdout=subprocess.PIPE, check=False)
data, out = p.stdout, {}
while data:
    h, data = data.split(b"\r\n\r\n", 1)
    n = int(next(x.split(b":",1)[1] for x in h.split(b"\r\n") if x.lower().startswith(b"content-length:")))
    m = json.loads(data[:n]); data = data[n:]
    if "id" in m: out[m["id"]] = m
assert out[2]["result"]["range"]["start"] == {"line":0,"character":3}, out[2]
assert len(out[3]["result"]) == 2, out[3]
assert len(out[4]["result"]["changes"][uri]) == 2, out[4]
assert any(s["name"] == "add" for s in out[5]["result"]), out[5]
print("lsp phase 4: navigation and rename passed")
PY
