#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" <<'PY'
import json
import pathlib
import subprocess
import sys
import tempfile

def frame(value):
    body = json.dumps(value, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(body) + body

with tempfile.TemporaryDirectory() as directory:
    project = pathlib.Path(directory)
    package = project / "pats"
    package.mkdir()
    (package / "widget.kn").write_text(
        "pub fn packageFn() -> none { print(1); }\n", encoding="utf-8")
    uri = "file://" + str(project / "main.kn")
    request = b"".join([
        frame({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {
            "rootUri": "file://" + str(project)
        }}),
        frame({"jsonrpc": "2.0", "id": 2, "method": "workspace/symbol",
               "params": {"query": "packageFn"}}),
        frame({"jsonrpc": "2.0", "id": 3, "method": "shutdown"}),
        frame({"jsonrpc": "2.0", "method": "exit"}),
    ])
    result = subprocess.run([sys.argv[1], "lsp"], input=request,
                            stdout=subprocess.PIPE, check=False)
data = result.stdout
symbols = None
while data:
    header, data = data.split(b"\r\n\r\n", 1)
    length = int(next(part.split(b":", 1)[1] for part in header.split(b"\r\n")
                      if part.lower().startswith(b"content-length:")))
    message, data = data[:length], data[length:]
    value = json.loads(message)
    if value.get("id") == 2:
        symbols = value["result"]
assert symbols is not None, result.stdout
assert any(item["name"] == "packageFn" and item.get("containerName") == "widget" and
           item["location"]["uri"].endswith("/pats/widget.kn") and
           item["location"]["range"]["start"] == {"line": 0, "character": 7}
           for item in symbols), symbols
print("lsp stdlib/package index: project package symbols and locations passed")
PY
