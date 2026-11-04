#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" <<'PY'
import json, subprocess, sys

def frame(x):
    b = json.dumps(x, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(b) + b

uri = "file:///phase2-diagnostic-metadata.kn"
source = '@[deprecated("use replacement")]\nfn old() -> Int { return 1; }\nfn main() -> none { old(); }\n'
req = b"".join([
    frame({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}),
    frame({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":uri,"text":source}}}),
    frame({"jsonrpc":"2.0","id":2,"method":"shutdown"}), frame({"jsonrpc":"2.0","method":"exit"}),
])
p = subprocess.run([sys.argv[1], "lsp"], input=req, stdout=subprocess.PIPE, check=False)
data, diagnostics = p.stdout, []
while data:
    h, data = data.split(b"\r\n\r\n", 1)
    n = int(next(x.split(b":", 1)[1] for x in h.split(b"\r\n") if x.lower().startswith(b"content-length:")))
    m = json.loads(data[:n]); data = data[n:]
    if m.get("method") == "textDocument/publishDiagnostics": diagnostics.extend(m["params"]["diagnostics"])
assert diagnostics and all(d["source"] == "kirnc" for d in diagnostics), diagnostics
deprecated = next(d for d in diagnostics if d.get("code") == "W0110")
assert deprecated["tags"] == [2], deprecated
print("lsp diagnostics: kirnc source and deprecated tag metadata passed")
PY
