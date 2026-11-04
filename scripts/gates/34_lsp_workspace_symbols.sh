#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" <<'PY'
import json, subprocess, sys

def frame(x):
    b = json.dumps(x, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(b) + b

uri = "file:///phase7-open-symbols.kn"
source = "fn searchable(value: Int) -> Int { return value; }\n"
req = b"".join([
    frame({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}),
    frame({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":uri,"text":source}}}),
    frame({"jsonrpc":"2.0","id":2,"method":"workspace/symbol","params":{"query":"searchable"}}),
    frame({"jsonrpc":"2.0","id":3,"method":"shutdown"}), frame({"jsonrpc":"2.0","method":"exit"}),
])
p = subprocess.run([sys.argv[1], "lsp"], input=req, stdout=subprocess.PIPE, check=False)
data, result = p.stdout, None
while data:
    h, data = data.split(b"\r\n\r\n", 1)
    n = int(next(x.split(b":", 1)[1] for x in h.split(b"\r\n") if x.lower().startswith(b"content-length:")))
    m = json.loads(data[:n]); data = data[n:]
    if m.get("id") == 2: result = m["result"]
symbol = next(x for x in result if x["name"] == "searchable")
assert symbol["location"]["uri"] == uri, symbol
assert symbol["location"]["range"]["start"] == {"line": 0, "character": 3}, symbol
print("lsp workspace symbols: open-document locations passed")
PY
