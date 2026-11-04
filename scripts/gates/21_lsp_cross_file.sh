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
    (p / "helper.kn").write_text("pub fn greet() -> none { print(1); }\n")
    uri = "file://" + str(p / "main.kn")
    source = "import helper;\nfn main() -> none { helper.greet(); }\n"
    req = b"".join([
        frame({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"rootUri":"file://"+str(p)}}),
        frame({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":uri,"text":source}}}),
        frame({"jsonrpc":"2.0","id":2,"method":"textDocument/definition","params":{"textDocument":{"uri":uri},"position":{"line":1,"character":30}}}),
        frame({"jsonrpc":"2.0","id":3,"method":"textDocument/references","params":{"textDocument":{"uri":uri},"position":{"line":1,"character":30}}}),
        frame({"jsonrpc":"2.0","id":4,"method":"textDocument/rename","params":{"textDocument":{"uri":uri},"position":{"line":1,"character":30},"newName":"hello"}}),
        frame({"jsonrpc":"2.0","id":5,"method":"shutdown"}), frame({"jsonrpc":"2.0","method":"exit"}),
    ])
    pproc = subprocess.run([sys.argv[1], "lsp"], input=req, stdout=subprocess.PIPE, check=False)
data, out = pproc.stdout, {}
while data:
    h, data = data.split(b"\r\n\r\n", 1)
    n = int(next(x.split(b":",1)[1] for x in h.split(b"\r\n") if x.lower().startswith(b"content-length:")))
    m = json.loads(data[:n]); data = data[n:]
    if "id" in m: out[m["id"]] = m
assert out[2]["result"]["uri"].endswith("/helper.kn"), out[2]
assert any(x["uri"].endswith("/helper.kn") for x in out[3]["result"]), out[3]
assert any(k.endswith("/helper.kn") for k in out[4]["result"]["changes"]), out[4]
print("lsp phase 8: cross-file navigation and rename passed")
PY
