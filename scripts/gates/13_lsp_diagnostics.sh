#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" <<'PY'
import json, subprocess, sys

def frame(x):
    b = json.dumps(x, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(b) + b

requests = b"".join([
    frame({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}),
    frame({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{
        "textDocument":{"uri":"file:///phase1.kn","languageId":"kirn","version":1,
                         "text":"fn main( {\n"}}}),
    frame({"jsonrpc":"2.0","id":2,"method":"shutdown","params":None}),
    frame({"jsonrpc":"2.0","method":"exit","params":None}),
])
p = subprocess.run([sys.argv[1], "lsp"], input=requests, stdout=subprocess.PIPE, check=False)
if p.returncode: raise SystemExit(p.returncode)
data, messages = p.stdout, []
while data:
    h, data = data.split(b"\r\n\r\n", 1)
    n = int(next(x.split(b":",1)[1] for x in h.split(b"\r\n") if x.lower().startswith(b"content-length:")))
    messages.append(json.loads(data[:n])); data = data[n:]
diag = next(x for x in messages if x.get("method") == "textDocument/publishDiagnostics")
assert diag["params"]["uri"] == "file:///phase1.kn"
assert diag["params"]["diagnostics"], diag
assert all("range" in d and "message" in d and d["source"] == "kirnc" for d in diag["params"]["diagnostics"])
print("lsp phase 1: diagnostics passed")
PY
