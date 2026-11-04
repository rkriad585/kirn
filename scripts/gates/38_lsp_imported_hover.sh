#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" <<'PY'
import json, pathlib, subprocess, sys, tempfile

def frame(x):
    b = json.dumps(x, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(b) + b

with tempfile.TemporaryDirectory() as d:
    p = pathlib.Path(d)
    helper = p / "helper.kn"
    helper.write_text("# Returns the answer from the helper module.\npub fn answer() -> Int { return 42; }\n")
    main = p / "main.kn"
    source = "import helper;\nfn main() -> none { helper.answer(); }\n"
    main.write_text(source)
    uri = "file://" + str(main)
    req = b"".join([
        frame({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"rootUri":"file://" + d}}),
        frame({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":uri,"text":source}}}),
        frame({"jsonrpc":"2.0","id":2,"method":"textDocument/hover","params":{"textDocument":{"uri":uri},"position":{"line":1,"character":27}}}),
        frame({"jsonrpc":"2.0","id":3,"method":"shutdown"}), frame({"jsonrpc":"2.0","method":"exit"}),
    ])
    result = subprocess.run([sys.argv[1], "lsp"], input=req, stdout=subprocess.PIPE, check=False)
data, hover = result.stdout, None
while data:
    h, data = data.split(b"\r\n\r\n", 1)
    n = int(next(x.split(b":", 1)[1] for x in h.split(b"\r\n") if x.lower().startswith(b"content-length:")))
    m = json.loads(data[:n]); data = data[n:]
    if m.get("id") == 2: hover = m["result"]
value = hover["contents"]["value"]
assert "fn answer() -> Int" in value and "Returns the answer" in value, hover
print("lsp hover: imported module signature and docs passed")
PY
