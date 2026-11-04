#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" "$root/build/kirncheck" <<'PY'
import json, re, subprocess, sys, tempfile, pathlib

def frame(x):
    b = json.dumps(x, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(b) + b

source = "fn main() -> none {\n  x: Str = 1;\n}\n"
with tempfile.TemporaryDirectory() as d:
    path = pathlib.Path(d) / "rosetta.kn"
    path.write_text(source)
    cli = subprocess.run([sys.argv[2], str(path)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, check=False).stdout
    uri = "file://" + str(path)
    req = b"".join([
        frame({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"rootUri":"file://"+d}}),
        frame({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":uri,"text":source}}}),
        frame({"jsonrpc":"2.0","id":2,"method":"shutdown"}), frame({"jsonrpc":"2.0","method":"exit"}),
    ])
    wire = subprocess.run([sys.argv[1], "lsp"], input=req, stdout=subprocess.PIPE, check=False).stdout
data, messages = wire, []
while data:
    h, data = data.split(b"\r\n\r\n", 1)
    n = int(next(x.split(b":",1)[1] for x in h.split(b"\r\n") if x.lower().startswith(b"content-length:")))
    messages.append(json.loads(data[:n])); data = data[n:]
diagnostics = next(m["params"]["diagnostics"] for m in messages if m.get("method") == "textDocument/publishDiagnostics")
assert diagnostics, diagnostics
for diagnostic in diagnostics:
    line = diagnostic["range"]["start"]["line"] + 1
    col = diagnostic["range"]["start"]["character"] + 1
    assert any(f":{line}:{col}:" in row and diagnostic["message"] in row for row in cli.splitlines()), (diagnostic, cli)
print("lsp rosetta: compiler diagnostic locations and messages match")
PY
