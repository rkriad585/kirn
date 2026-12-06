#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" <<'PY'
import json, pathlib, subprocess, sys, tempfile

def frame(value):
    body = json.dumps(value, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(body) + body

def run(server, root, files, requests):
    messages = [frame({"jsonrpc":"2.0", "id":1, "method":"initialize",
                       "params":{"rootUri":"file://" + str(root)}})]
    for path in files:
        messages.append(frame({"jsonrpc":"2.0", "method":"textDocument/didOpen",
                               "params":{"textDocument":{"uri":"file://" + str(path),
                               "text":path.read_text()}}}))
    messages += [frame(x) for x in requests]
    messages += [frame({"jsonrpc":"2.0", "id":90, "method":"shutdown"}),
                 frame({"jsonrpc":"2.0", "method":"exit"})]
    raw = subprocess.run([server, "lsp"], input=b"".join(messages),
                         stdout=subprocess.PIPE, check=False).stdout
    out = {}
    while raw:
        header, raw = raw.split(b"\r\n\r\n", 1)
        length = int(next(x.split(b":", 1)[1] for x in header.split(b"\r\n")
                          if x.lower().startswith(b"content-length:")))
        payload, raw = raw[:length], raw[length:]
        value = json.loads(payload)
        if "id" in value: out[value["id"]] = value
    return out

with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory)
    (root / "pkg").mkdir()
    alpha = root / "pkg" / "alpha.kn"
    beta = root / "beta.kn"
    alpha.write_text("pub fn ping() -> none { print(1); }\n")
    beta.write_text("pub fn ping() -> none { print(2); }\n")

    alias = root / "alias.kn"
    alias.write_text("from pkg.alpha import ping as pong;\nfn main() -> none { pong(); }\n")
    alias_uri = "file://" + str(alias)
    alias_pos = {"line": 1, "character": 20}
    out = run(sys.argv[1], root, [alpha, beta, alias], [
        {"jsonrpc":"2.0", "id":2, "method":"textDocument/definition",
         "params":{"textDocument":{"uri":alias_uri}, "position":alias_pos}},
        {"jsonrpc":"2.0", "id":3, "method":"textDocument/references",
         "params":{"textDocument":{"uri":alias_uri}, "position":alias_pos}},
        {"jsonrpc":"2.0", "id":4, "method":"textDocument/rename",
         "params":{"textDocument":{"uri":alias_uri}, "position":alias_pos,
                   "newName":"call_ping"}},
    ])
    assert out[2]["result"]["uri"].endswith("/pkg/alpha.kn"), out[2]
    refs = out[3]["result"]
    assert len(refs) == 2 and all(x["uri"].endswith("/alias.kn") for x in refs), out[3]
    changes = out[4]["result"]["changes"]
    assert list(changes) == [alias_uri] and len(changes[alias_uri]) == 2, out[4]

    dotted = root / "dotted.kn"
    dotted.write_text("import pkg.alpha;\nfn main() -> none { pkg.alpha.ping(); pkg.alpha.ping(); }\n")
    dotted_uri = "file://" + str(dotted)
    out = run(sys.argv[1], root, [alpha, beta, dotted], [
        {"jsonrpc":"2.0", "id":5, "method":"textDocument/definition",
         "params":{"textDocument":{"uri":dotted_uri}, "position":{"line":1, "character":30}}},
        {"jsonrpc":"2.0", "id":6, "method":"textDocument/references",
         "params":{"textDocument":{"uri":dotted_uri}, "position":{"line":1, "character":30}}},
    ])
    assert out[5]["result"]["uri"].endswith("/pkg/alpha.kn"), out[5]
    refs = out[6]["result"]
    assert len(refs) == 3, out[6]
    assert not any(x["uri"].endswith("/beta.kn") for x in refs), out[6]
    assert len({(x["uri"], x["range"]["start"]["line"],
                 x["range"]["start"]["character"]) for x in refs}) == 3, out[6]
print("lsp navigation: aliased direct imports, dotted modules, and dedup passed")
PY
