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
    (p / "helper.kn").write_text("fn broken( {\n")
    uri = "file://" + str(p / "main.kn")
    req = b"".join([
        frame({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"rootUri":"file://"+str(p)}}),
        frame({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":uri,"text":"import helper;\nfn main() -> none { print(1); }"}}}),
        frame({"jsonrpc":"2.0","id":2,"method":"shutdown"}),
        frame({"jsonrpc":"2.0","method":"exit"}),
    ])
    out = subprocess.run([sys.argv[1], "lsp"], input=req, stdout=subprocess.PIPE, check=False).stdout
msgs = []
while out:
    h, out = out.split(b"\r\n\r\n", 1)
    n = int(next(x.split(b":",1)[1] for x in h.split(b"\r\n") if x.lower().startswith(b"content-length:")))
    msgs.append(json.loads(out[:n])); out = out[n:]
uris = {m["params"]["uri"] for m in msgs if m.get("method") == "textDocument/publishDiagnostics"}
assert any(u.endswith("/main.kn") for u in uris), uris
assert any(u.endswith("/helper.kn") for u in uris), uris
print("lsp phase 2: dependency diagnostics passed")
PY
