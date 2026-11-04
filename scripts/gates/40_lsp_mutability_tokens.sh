#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" <<'PY'
import json, subprocess, sys

def frame(x):
    b = json.dumps(x, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(b) + b

uri = "file:///phase5-mutability.kn"
source = "fn main() -> none {\n    var mutableValue = 1;\n    const fixedValue = 2;\n    print(mutableValue, fixedValue);\n}\n"
req = b"".join([
    frame({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}),
    frame({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":uri,"text":source}}}),
    frame({"jsonrpc":"2.0","id":2,"method":"textDocument/semanticTokens/full","params":{"textDocument":{"uri":uri}}}),
    frame({"jsonrpc":"2.0","id":3,"method":"shutdown"}), frame({"jsonrpc":"2.0","method":"exit"}),
])
p = subprocess.run([sys.argv[1], "lsp"], input=req, stdout=subprocess.PIPE, check=False)
data, encoded = p.stdout, None
while data:
    h, data = data.split(b"\r\n\r\n", 1)
    n = int(next(x.split(b":", 1)[1] for x in h.split(b"\r\n") if x.lower().startswith(b"content-length:")))
    m = json.loads(data[:n]); data = data[n:]
    if m.get("id") == 2: encoded = m["result"]["data"]
tokens, line, col = [], 0, 0
for i in range(0, len(encoded), 5):
    dl, dc, length, typ, modifiers = encoded[i:i+5]
    line += dl; col = col + dc if dl == 0 else dc
    tokens.append((line, col, length, typ, modifiers))
line_text = source.splitlines()[3]
mutable_col = line_text.index("mutableValue")
const_col = line_text.index("fixedValue")
assert (3, mutable_col, len("mutableValue"), 0, 4) in tokens, tokens
assert (3, const_col, len("fixedValue"), 0, 2) in tokens, tokens
print("lsp semantic tokens: checker mutability modifiers passed")
PY
