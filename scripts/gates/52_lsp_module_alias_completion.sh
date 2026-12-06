#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" <<'PY'
import json, pathlib, subprocess, sys, tempfile

def frame(value):
    body = json.dumps(value, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(body) + body

with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory); (root / "pkg").mkdir()
    alpha = root / "pkg" / "alpha.kn"
    beta = root / "pkg" / "beta.kn"
    alpha.write_text("pub fn only_alpha() -> none { }\n")
    beta.write_text("pub fn only_beta() -> none { }\n")
    main = root / "main.kn"
    source = "import pkg.alpha as pa;\nimport pkg.beta;\nfn main() -> none { pa. }\n"
    main.write_text(source)
    uri = "file://" + str(main)
    requests = [frame({"jsonrpc":"2.0", "id":1, "method":"initialize",
                       "params":{"rootUri":"file://" + str(root)}})]
    for path in (alpha, beta, main):
        requests.append(frame({"jsonrpc":"2.0", "method":"textDocument/didOpen",
                               "params":{"textDocument":{"uri":"file://" + str(path),
                               "text":path.read_text()}}}))
    requests += [frame({"jsonrpc":"2.0", "id":2, "method":"textDocument/completion",
                        "params":{"textDocument":{"uri":uri},
                                  "position":{"line":2, "character":23}}}),
                 frame({"jsonrpc":"2.0", "id":3, "method":"shutdown"}),
                 frame({"jsonrpc":"2.0", "method":"exit"})]
    raw = subprocess.run([sys.argv[1], "lsp"], input=b"".join(requests),
                         stdout=subprocess.PIPE, check=False).stdout
    out = {}
    while raw:
        header, raw = raw.split(b"\r\n\r\n", 1)
        length = int(next(x.split(b":", 1)[1] for x in header.split(b"\r\n")
                          if x.lower().startswith(b"content-length:")))
        value, raw = json.loads(raw[:length]), raw[length:]
        if "id" in value: out[value["id"]] = value
    labels = {item["label"] for item in out[2]["result"]["items"]}
    assert "only_alpha" in labels and "only_beta" not in labels, labels
print("lsp completion: module alias members passed")
PY
