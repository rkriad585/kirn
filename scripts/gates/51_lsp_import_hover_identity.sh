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
    alpha.write_text("# Sends a heartbeat.\npub fn ping(value: Int) -> Str { return \"ok\"; }\n")
    main = root / "main.kn"
    main.write_text("import pkg.alpha as pa;\nfrom pkg.alpha import ping as pong;\nfn main() -> none { pa.ping(1); pong(1); }\n")
    uri = "file://" + str(main)
    requests = [frame({"jsonrpc":"2.0", "id":1, "method":"initialize",
                       "params":{"rootUri":"file://" + str(root)}})]
    for path in (alpha, main):
        requests.append(frame({"jsonrpc":"2.0", "method":"textDocument/didOpen",
                               "params":{"textDocument":{"uri":"file://" + str(path),
                               "text":path.read_text()}}}))
    requests += [frame({"jsonrpc":"2.0", "id":2, "method":"textDocument/hover",
                        "params":{"textDocument":{"uri":uri},
                                  "position":{"line":2, "character":24}}}),
                 frame({"jsonrpc":"2.0", "id":3, "method":"textDocument/hover",
                        "params":{"textDocument":{"uri":uri},
                                  "position":{"line":2, "character":36}}}),
                 frame({"jsonrpc":"2.0", "id":4, "method":"shutdown"}),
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
    for request_id in (2, 3):
        value = out[request_id]["result"]["contents"]["value"]
        assert "fn ping(" in value and "Int" in value and "Str" in value, out[request_id]
print("lsp hover: module and direct import aliases passed")
PY
