#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" <<'PY'
import json, subprocess, sys

def frame(x):
    b = json.dumps(x, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(b) + b

uri = "file:///phase5-checker-tokens.kn"
source = "fn make() -> Int { return 1; }\nfn use() { var value = make(); print(value); }\n"
req = b"".join([
    frame({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}),
    frame({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":uri,"text":source}}}),
    frame({"jsonrpc":"2.0","id":2,"method":"textDocument/semanticTokens/full","params":{"textDocument":{"uri":uri}}}),
    frame({"jsonrpc":"2.0","id":3,"method":"shutdown"}), frame({"jsonrpc":"2.0","method":"exit"}),
])
p = subprocess.run([sys.argv[1], "lsp"], input=req, stdout=subprocess.PIPE, check=False)
data, result = p.stdout, None
while data:
    h, data = data.split(b"\r\n\r\n", 1)
    n = int(next(x.split(b":", 1)[1] for x in h.split(b"\r\n") if x.lower().startswith(b"content-length:")))
    m = json.loads(data[:n]); data = data[n:]
    if m.get("id") == 2: result = m["result"]["data"]
tokens, line, col = [], 0, 0
for i in range(0, len(result), 5):
    dl, dc, length, typ, mods = result[i:i+5]
    line += dl
    col = col + dc if dl == 0 else dc
    tokens.append((line, col, length, typ))
assert (1, 23, 4, 1) in tokens, tokens
assert (1, 15, 5, 0) in tokens, tokens
print("lsp semantic tokens: checker-resolved function/variable kinds passed")
PY
