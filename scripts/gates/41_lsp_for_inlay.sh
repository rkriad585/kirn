#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" <<'PY'
import json
import subprocess
import sys

def frame(value):
    body = json.dumps(value, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(body) + body

uri = "file:///phase5-for-inlay.kn"
source = "fn main() -> none {\n    for item in range(3) {\n        print(item);\n    }\n}\n"
request = b"".join([
    frame({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}}),
    frame({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
        "textDocument": {"uri": uri, "text": source}
    }}),
    frame({"jsonrpc": "2.0", "id": 2, "method": "textDocument/inlayHint", "params": {
        "textDocument": {"uri": uri}, "range": {
            "start": {"line": 0, "character": 0},
            "end": {"line": 4, "character": 0}
        }
    }}),
    frame({"jsonrpc": "2.0", "id": 3, "method": "shutdown"}),
    frame({"jsonrpc": "2.0", "method": "exit"}),
])
result = subprocess.run([sys.argv[1], "lsp"], input=request,
                        stdout=subprocess.PIPE, check=False)
data = result.stdout
hints = None
while data:
    header, data = data.split(b"\r\n\r\n", 1)
    length = int(next(part.split(b":", 1)[1] for part in header.split(b"\r\n")
                      if part.lower().startswith(b"content-length:")))
    message, data = data[:length], data[length:]
    value = json.loads(message)
    if value.get("id") == 2:
        hints = value["result"]

assert hints is not None, result.stdout
assert any(h["label"] == ": Int64" and h["position"] ==
           {"line": 1, "character": 11} for h in hints), hints
print("lsp inlay hints: inferred for binding passed")
PY
