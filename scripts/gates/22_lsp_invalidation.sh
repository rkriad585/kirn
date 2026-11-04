#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" <<'PY'
import json, subprocess, sys, tempfile, pathlib

def frame(x):
    b = json.dumps(x, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(b) + b

with tempfile.TemporaryDirectory() as d:
    p = pathlib.Path(d)
    helper = p / "helper.kn"; helper.write_text("pub fn greet() -> none { print(1); }\n")
    main = p / "main.kn"; main.write_text("import helper;\nfn main() -> none { helper.greet(); }\n")
    main_uri, helper_uri = "file://"+str(main), "file://"+str(helper)
    req = b"".join([
        frame({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"rootUri":"file://"+str(p)}}),
        frame({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":main_uri,"text":main.read_text()}}}),
        frame({"jsonrpc":"2.0","method":"textDocument/didChange","params":{"textDocument":{"uri":helper_uri,"version":2},"contentChanges":[{"text":"pub fn broken( {\n"}]}}),
        frame({"jsonrpc":"2.0","id":2,"method":"shutdown"}), frame({"jsonrpc":"2.0","method":"exit"}),
    ])
    pproc = subprocess.run([sys.argv[1], "lsp"], input=req, stdout=subprocess.PIPE, check=False)
data, messages = pproc.stdout, []
while data:
    h, data = data.split(b"\r\n\r\n", 1)
    n = int(next(x.split(b":",1)[1] for x in h.split(b"\r\n") if x.lower().startswith(b"content-length:")))
    messages.append(json.loads(data[:n])); data = data[n:]
assert sum(m.get("method") == "textDocument/publishDiagnostics" and m["params"]["uri"] == main_uri for m in messages) >= 2
assert any(m.get("method") == "textDocument/publishDiagnostics" and m["params"]["uri"] == helper_uri and m["params"]["diagnostics"] for m in messages)
print("lsp phase 8: dependent invalidation passed")
PY
