#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" "$root" <<'PY'
import json, subprocess, sys

def frame(x):
    b = json.dumps(x, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(b) + b

root = sys.argv[2]
uri = "file:///phase7.kn"
source = "sq"
req = b"".join([
    frame({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"rootUri":"file://"+root}}),
    frame({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":uri,"text":source}}}),
    frame({"jsonrpc":"2.0","id":2,"method":"textDocument/completion","params":{"textDocument":{"uri":uri},"position":{"line":0,"character":2}}}),
    frame({"jsonrpc":"2.0","id":3,"method":"workspace/symbol","params":{"query":"sqrt"}}),
    frame({"jsonrpc":"2.0","id":4,"method":"shutdown"}), frame({"jsonrpc":"2.0","method":"exit"}),
])
p = subprocess.run([sys.argv[1], "lsp"], input=req, stdout=subprocess.PIPE, check=False)
data, out = p.stdout, {}
while data:
    h, data = data.split(b"\r\n\r\n", 1)
    n = int(next(x.split(b":",1)[1] for x in h.split(b"\r\n") if x.lower().startswith(b"content-length:")))
    m = json.loads(data[:n]); data = data[n:]
    if "id" in m: out[m["id"]] = m
assert any(x["label"] == "sqrt" for x in out[2]["result"]["items"]), out[2]
assert any(x["name"] == "sqrt" for x in out[3]["result"]), out[3]
print("lsp phase 7: stdlib index passed")
PY
