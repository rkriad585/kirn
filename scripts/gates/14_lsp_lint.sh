#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" <<'PY'
import json, subprocess, sys, tempfile, pathlib

def frame(x):
    b = json.dumps(x, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(b) + b

def run(server, project):
    uri = "file://" + str(project)
    req = b"".join([
        frame({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"rootUri":uri}}),
        frame({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":uri+"/main.kn","text":"fn main() -> none { const x: Int = 1; }"}}}),
        frame({"jsonrpc":"2.0","id":2,"method":"shutdown","params":None}),
        frame({"jsonrpc":"2.0","method":"exit"}),
    ])
    p = subprocess.run([server, "lsp"], input=req, stdout=subprocess.PIPE, check=False)
    data, out = p.stdout, []
    while data:
        h, data = data.split(b"\r\n\r\n", 1)
        n = int(next(x.split(b":",1)[1] for x in h.split(b"\r\n") if x.lower().startswith(b"content-length:")))
        out.append(json.loads(data[:n])); data = data[n:]
    return next(x["params"]["diagnostics"] for x in out if x.get("method") == "textDocument/publishDiagnostics")

with tempfile.TemporaryDirectory() as d:
    project = pathlib.Path(d)
    (project / "kirn.toml").write_text('[lint]\nallow = ["W0102"]\n')
    before = run(sys.argv[1], project)
    assert not any(x.get("code") == "W0102" for x in before), before
    (project / "kirn.toml").write_text('[lint]\ndeny = ["W0102"]\n')
    # Configuration is re-read for a fresh session; deny upgrades the warning.
    after = run(sys.argv[1], project)
    found = next(x for x in after if x.get("code") == "W0102")
    assert found["severity"] == 1, found
print("lsp phase 2: lint configuration passed")
PY
