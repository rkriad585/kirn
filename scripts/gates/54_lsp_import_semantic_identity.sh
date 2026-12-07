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
    alpha.write_text("pub fn ping() -> none { }\n")
    main = root / "main.kn"
    source = "from pkg.alpha import ping as pong;\nimport pkg.alpha as pa;\nfn main() -> none { pong(); pa.ping(); }\n"
    main.write_text(source); uri = "file://" + str(main)
    requests = [frame({"jsonrpc":"2.0", "id":1, "method":"initialize",
                       "params":{"rootUri":"file://" + str(root)}})]
    for path in (alpha, main):
        requests.append(frame({"jsonrpc":"2.0", "method":"textDocument/didOpen",
                               "params":{"textDocument":{"uri":"file://" + str(path),
                               "text":path.read_text()}}}))
    requests += [frame({"jsonrpc":"2.0", "id":2, "method":"textDocument/semanticTokens/full",
                        "params":{"textDocument":{"uri":uri}}}),
                 frame({"jsonrpc":"2.0", "id":3, "method":"shutdown"}),
                 frame({"jsonrpc":"2.0", "method":"exit"})]
    raw = subprocess.run([sys.argv[1], "lsp"], input=b"".join(requests),
                         stdout=subprocess.PIPE, check=False).stdout
    result = None
    while raw:
        header, raw = raw.split(b"\r\n\r\n", 1)
        length = int(next(x.split(b":", 1)[1] for x in header.split(b"\r\n")
                          if x.lower().startswith(b"content-length:")))
        value, raw = json.loads(raw[:length]), raw[length:]
        if value.get("id") == 2: result = value["result"]["data"]
    tokens = []; line = col = 0
    for i in range(0, len(result), 5):
        dl, dc, length, typ, mods = result[i:i+5]
        line += dl; col = col + dc if dl == 0 else dc
        tokens.append((line, col, length, typ))
    # `pong` and qualified `ping` are function tokens (type 1); `pa` remains
    # a normal imported module binding rather than being misclassified.
    assert (2, 20, 4, 1) in tokens, tokens
    assert (2, 31, 4, 1) in tokens, tokens
print("lsp semantic tokens: imported aliases preserved function identity")
PY
