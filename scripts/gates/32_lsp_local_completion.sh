#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" <<'PY'
import json, subprocess, sys

def frame(x):
    b = json.dumps(x, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(b) + b

uri = "file:///phase3-local-completion.kn"
source = "fn outer(arg: Int) -> Int {\n    var value = arg;\n    return value;\n}\n\n"
req = b"".join([
    frame({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}),
    frame({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":uri,"text":source}}}),
    frame({"jsonrpc":"2.0","id":2,"method":"textDocument/completion","params":{"textDocument":{"uri":uri},"position":{"line":4,"character":0}}}),
    frame({"jsonrpc":"2.0","id":3,"method":"shutdown"}), frame({"jsonrpc":"2.0","method":"exit"}),
])
p = subprocess.run([sys.argv[1], "lsp"], input=req, stdout=subprocess.PIPE, check=False)
data, out = p.stdout, None
while data:
    h, data = data.split(b"\r\n\r\n", 1)
    n = int(next(x.split(b":", 1)[1] for x in h.split(b"\r\n") if x.lower().startswith(b"content-length:")))
    m = json.loads(data[:n]); data = data[n:]
    if m.get("id") == 2: out = m["result"]
labels = {item["label"]: item for item in out["items"]}
assert {"outer", "arg", "value"}.issubset(labels), labels
assert labels["arg"]["detail"].startswith("parameter"), labels["arg"]
assert labels["value"]["detail"].startswith("variable:"), labels["value"]
print("lsp completion: checker-backed parameters and locals passed")
PY
