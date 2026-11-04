#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" <<'PY'
import json, subprocess, sys

def frame(x):
    b = json.dumps(x, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(b) + b

uri = "file:///phase5.kn"
source = "fn f() { var x = 1; const y = x; print(y); }\n"
req = b"".join([
    frame({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}),
    frame({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":uri,"text":source}}}),
    frame({"jsonrpc":"2.0","id":2,"method":"textDocument/semanticTokens/full","params":{"textDocument":{"uri":uri}}}),
    frame({"jsonrpc":"2.0","id":3,"method":"textDocument/inlayHint","params":{"textDocument":{"uri":uri},"range":{"start":{"line":0,"character":0},"end":{"line":1,"character":0}}}}),
    frame({"jsonrpc":"2.0","id":4,"method":"shutdown"}), frame({"jsonrpc":"2.0","method":"exit"}),
])
p = subprocess.run([sys.argv[1], "lsp"], input=req, stdout=subprocess.PIPE, check=False)
data, out = p.stdout, {}
while data:
    h, data = data.split(b"\r\n\r\n", 1)
    n = int(next(x.split(b":",1)[1] for x in h.split(b"\r\n") if x.lower().startswith(b"content-length:")))
    m = json.loads(data[:n]); data = data[n:]
    if "id" in m: out[m["id"]] = m
assert len(out[2]["result"]["data"]) >= 5, out[2]
assert len(out[3]["result"]) == 2, out[3]
assert all(h["label"].startswith(": ") for h in out[3]["result"])
print("lsp phase 5: semantic tokens and inlay hints passed")
PY
