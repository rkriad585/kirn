#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" <<'PY'
import json, subprocess, sys

def frame(x):
    b = json.dumps(x, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(b) + b

uri = "file:///tmp/kirn%20incremental.kn"
old = "fn main() -> none { print(1); }\n"
req = b"".join([
    frame({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"rootUri":"file:///tmp/kirn%20workspace"}}),
    frame({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":uri,"text":old,"version":1}}}),
    frame({"jsonrpc":"2.0","method":"textDocument/didChange","params":{"textDocument":{"uri":uri,"version":2},"contentChanges":[{"range":{"start":{"line":0,"character":26},"end":{"line":0,"character":27}},"text":"2"}]}}),
    frame({"jsonrpc":"2.0","id":2,"method":"textDocument/hover","params":{"textDocument":{"uri":uri},"position":{"line":0,"character":4}}}),
    frame({"jsonrpc":"2.0","id":3,"method":"shutdown"}), frame({"jsonrpc":"2.0","method":"exit"}),
])
p = subprocess.run([sys.argv[1], "lsp"], input=req, stdout=subprocess.PIPE, check=False)
data, out = p.stdout, {}
while data:
    h, data = data.split(b"\r\n\r\n", 1)
    n = int(next(x.split(b":",1)[1] for x in h.split(b"\r\n") if x.lower().startswith(b"content-length:")))
    m = json.loads(data[:n]); data = data[n:]
    if "id" in m: out[m["id"]] = m
assert "fn main" in out[2]["result"]["contents"]["value"], out[2]
print("lsp incremental sync: ranged edit and encoded URI passed")
PY
