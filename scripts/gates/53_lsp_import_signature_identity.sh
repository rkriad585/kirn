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
    alpha.write_text("pub fn ping(first: Int, second: Str) -> Bool { return true; }\n")
    main = root / "main.kn"
    line = "fn main() -> none { pa.ping(1, 2); pong(1, 2); }"
    main.write_text("import pkg.alpha as pa;\nfrom pkg.alpha import ping as pong;\n" + line + "\n")
    uri = "file://" + str(main)
    # Both requests are inside the second argument of their respective calls.
    pa_second = line.index("pa.ping") + len("pa.ping(1, ")
    pong_second = line.index("pong") + len("pong(1, ")
    requests = [frame({"jsonrpc":"2.0", "id":1, "method":"initialize",
                       "params":{"rootUri":"file://" + str(root)}})]
    for path in (alpha, main):
        requests.append(frame({"jsonrpc":"2.0", "method":"textDocument/didOpen",
                               "params":{"textDocument":{"uri":"file://" + str(path),
                               "text":path.read_text()}}}))
    requests += [frame({"jsonrpc":"2.0", "id":2, "method":"textDocument/signatureHelp",
                        "params":{"textDocument":{"uri":uri},
                                  "position":{"line":2, "character":pa_second}}}),
                 frame({"jsonrpc":"2.0", "id":3, "method":"textDocument/signatureHelp",
                        "params":{"textDocument":{"uri":uri},
                                  "position":{"line":2, "character":pong_second}}}),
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
        result = out[request_id]["result"]
        assert "ping(" in result["signatures"][0]["label"], out[request_id]
        assert "first: Int" in result["signatures"][0]["label"], out[request_id]
        assert result["activeParameter"] == 1, out[request_id]
print("lsp signature help: module and direct import aliases passed")
PY
