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
    beta = root / "beta.kn"
    alpha.write_text("pub fn ping() -> none { print(1); }\n")
    beta.write_text("pub fn ping() -> none { print(2); }\n")
    main = root / "main.kn"
    source = "import pkg.alpha as pa;\nfn main() -> none { pa.ping(); pa.ping(); }\n"
    main.write_text(source)
    uri = "file://" + str(main)

    requests = [frame({"jsonrpc":"2.0", "id":1, "method":"initialize",
                       "params":{"rootUri":"file://" + str(root)}})]
    for path in (alpha, beta, main):
        requests.append(frame({"jsonrpc":"2.0", "method":"textDocument/didOpen",
                               "params":{"textDocument":{"uri":"file://" + str(path),
                               "text":path.read_text()}}}))
    requests += [frame({"jsonrpc":"2.0", "id":2, "method":"textDocument/definition",
                        "params":{"textDocument":{"uri":uri},
                                  "position":{"line":1, "character":24}}}),
                 frame({"jsonrpc":"2.0", "id":3, "method":"textDocument/references",
                        "params":{"textDocument":{"uri":uri},
                                  "position":{"line":1, "character":24}}}),
                 frame({"jsonrpc":"2.0", "id":4, "method":"textDocument/rename",
                        "params":{"textDocument":{"uri":uri},
                                  "position":{"line":1, "character":24},
                                  "newName":"pong"}}),
                 frame({"jsonrpc":"2.0", "id":5, "method":"shutdown"}),
                 frame({"jsonrpc":"2.0", "method":"exit"})]
    result = subprocess.run([sys.argv[1], "lsp"], input=b"".join(requests),
                            stdout=subprocess.PIPE, check=False)
    raw, out = result.stdout, {}
    while raw:
        header, raw = raw.split(b"\r\n\r\n", 1)
        length = int(next(x.split(b":", 1)[1] for x in header.split(b"\r\n")
                          if x.lower().startswith(b"content-length:")))
        value, raw = json.loads(raw[:length]), raw[length:]
        if "id" in value: out[value["id"]] = value
    assert out[2]["result"]["uri"].endswith("/pkg/alpha.kn"), out[2]
    refs = out[3]["result"]
    assert len(refs) == 3, out[3]
    assert not any(item["uri"].endswith("/beta.kn") for item in refs), out[3]
    changes = out[4]["result"]["changes"]
    alpha_uri = "file://" + str(alpha)
    assert set(changes) == {uri, alpha_uri}, out[4]
    assert len(changes[uri]) == 2 and len(changes[alpha_uri]) == 1, out[4]
print("lsp navigation: module import alias identity passed")
PY
