#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" <<'PY'
import json, pathlib, subprocess, sys, tempfile

def frame(x):
    b = json.dumps(x, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(b) + b

with tempfile.TemporaryDirectory() as d:
    stdlib = pathlib.Path(d) / "stdlib" / "lib"
    stdlib.mkdir(parents=True)
    (stdlib / "fake.kn").write_text('''# pub fn from_comment() -> none {}
var text = "pub fn from_string() -> none {}";
pub fn real_api() -> none { }
''')
    req = b"".join([
        frame({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"rootUri":"file://" + d}}),
        frame({"jsonrpc":"2.0","id":2,"method":"workspace/symbol","params":{"query":"api"}}),
        frame({"jsonrpc":"2.0","id":3,"method":"workspace/symbol","params":{"query":"from_"}}),
        frame({"jsonrpc":"2.0","id":4,"method":"shutdown"}), frame({"jsonrpc":"2.0","method":"exit"}),
    ])
    p = subprocess.run([sys.argv[1], "lsp"], input=req, stdout=subprocess.PIPE, check=False)
data, out = p.stdout, {}
while data:
    h, data = data.split(b"\r\n\r\n", 1)
    n = int(next(x.split(b":", 1)[1] for x in h.split(b"\r\n") if x.lower().startswith(b"content-length:")))
    m = json.loads(data[:n]); data = data[n:]
    if "id" in m: out[m["id"]] = m
assert [x["name"] for x in out[2]["result"]] == ["real_api"], out[2]
assert all(x["name"] not in {"from_comment", "from_string"} or x["containerName"] != "fake" for x in out[3]["result"]), out[3]
print("lsp stdlib index: parser excludes comments/strings passed")
PY
