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

def format_once(binary, uri, source, request_id):
    request = b"".join([
        frame({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}}),
        frame({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
            "textDocument": {"uri": uri, "text": source}
        }}),
        frame({"jsonrpc": "2.0", "id": request_id, "method": "textDocument/formatting",
               "params": {"textDocument": {"uri": uri}, "options": {}}}),
        frame({"jsonrpc": "2.0", "id": 9, "method": "shutdown"}),
        frame({"jsonrpc": "2.0", "method": "exit"}),
    ])
    result = subprocess.run([binary, "lsp"], input=request,
                            stdout=subprocess.PIPE, check=False)
    data = result.stdout
    while data:
        header, data = data.split(b"\r\n\r\n", 1)
        length = int(next(part.split(b":", 1)[1] for part in header.split(b"\r\n")
                          if part.lower().startswith(b"content-length:")))
        message, data = data[:length], data[length:]
        value = json.loads(message)
        if value.get("id") == request_id:
            return value["result"][0]["newText"]
    raise AssertionError(result.stdout)

uri = "file:///phase6-top-level.kn"
source = "fn first() -> none { print(1); }\nfn second() -> none { print(2); }\n"
first = format_once(sys.argv[1], uri, source, 2)
second = format_once(sys.argv[1], uri, first, 2)
assert first == second, (first, second)
assert "}\n\nfn second" in first, repr(first)
assert "}\n\n\nfn second" not in first, repr(first)
print("lsp formatter: top-level spacing and fixed point passed")
PY
