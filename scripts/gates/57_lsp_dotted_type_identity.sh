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
    (project / "one").mkdir()
    (project / "two").mkdir()
    (project / "one" / "alpha.kn").write_text(
        "pub fn pick(value: Int) -> Int { return value; }\n", encoding="utf-8")
    (project / "two" / "alpha.kn").write_text(
        "pub fn pick(value: Str) -> Str { return value; }\n", encoding="utf-8")
    source = (
        "import one.alpha as oa;\n"
        "import two.alpha as ta;\n"
        "fn main() -> none { oa.pick(1); ta.pick(\"ok\"); }\n"
    )
    main = project / "main.kn"
    uri = "file://" + str(main)
    request = b"".join([
        frame({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {
            "rootUri": "file://" + str(project)
        }}),
        frame({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
            "textDocument": {"uri": uri, "text": source}
        }}),
        frame({"jsonrpc": "2.0", "id": 2, "method": "shutdown"}),
        frame({"jsonrpc": "2.0", "method": "exit"}),
    ])
    result = subprocess.run([sys.argv[1], "lsp"], input=request,
                            stdout=subprocess.PIPE, check=False)

data = result.stdout
diagnostics = None
while data:
    header, data = data.split(b"\r\n\r\n", 1)
    length = int(next(part.split(b":", 1)[1] for part in header.split(b"\r\n")
                      if part.lower().startswith(b"content-length:")))
    message, data = data[:length], data[length:]
    value = json.loads(message)
    if value.get("method") == "textDocument/publishDiagnostics" and \
       value["params"]["uri"] == uri:
        diagnostics = value["params"]["diagnostics"]
assert diagnostics is not None, result.stdout
messages = [item["message"] for item in diagnostics]
assert not messages, messages
print("lsp dotted modules: colliding basenames retain independent types")
PY
