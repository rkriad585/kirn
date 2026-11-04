#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" <<'PY'
import json, pathlib, subprocess, sys, tempfile

def frame(value):
    body = json.dumps(value, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(body) + body

with tempfile.TemporaryDirectory() as directory:
    p = pathlib.Path(directory)
    (p / "alpha.kn").write_text("pub fn ping() -> none { print(1); }\n")
    (p / "beta.kn").write_text("pub fn ping() -> none { print(2); }\n")
    main = p / "main.kn"
    source = "from alpha import ping;\nfn main() -> none { ping(); }\n"
    main.write_text(source)
    uri = "file://" + str(main)
    requests = [frame({"jsonrpc":"2.0","id":1,"method":"initialize",
                       "params":{"rootUri":"file://"+str(p)}})]
    for path in (p / "alpha.kn", p / "beta.kn", main):
        requests.append(frame({"jsonrpc":"2.0","method":"textDocument/didOpen",
                               "params":{"textDocument":{"uri":"file://"+str(path),
                               "text":path.read_text()}}}))
    requests += [frame({"jsonrpc":"2.0","id":2,"method":"textDocument/definition",
                        "params":{"textDocument":{"uri":uri},"position":{"line":1,"character":20}}}),
                 frame({"jsonrpc":"2.0","id":3,"method":"textDocument/references",
                        "params":{"textDocument":{"uri":uri},"position":{"line":1,"character":20}}}),
                 frame({"jsonrpc":"2.0","id":4,"method":"textDocument/rename",
                        "params":{"textDocument":{"uri":uri},"position":{"line":1,"character":20},"newName":"pong"}}),
                 frame({"jsonrpc":"2.0","id":5,"method":"shutdown"}), frame({"jsonrpc":"2.0","method":"exit"})]
    result = subprocess.run([sys.argv[1], "lsp"], input=b"".join(requests),
                            stdout=subprocess.PIPE, check=False)
data, out = result.stdout, {}
while data:
    header, data = data.split(b"\r\n\r\n", 1)
    length = int(next(x.split(b":",1)[1] for x in header.split(b"\r\n")
                      if x.lower().startswith(b"content-length:")))
    message, data = data[:length], data[length:]
    value = json.loads(message)
    if "id" in value: out[value["id"]] = value
assert out[2]["result"]["uri"].endswith("/alpha.kn"), out[2]
assert all(item["uri"].endswith("/alpha.kn") or item["uri"].endswith("/main.kn")
           for item in out[3]["result"]), out[3]
assert not any(item["uri"].endswith("/beta.kn") for item in out[3]["result"]), out[3]
assert not any(key.endswith("/beta.kn") for key in out[4]["result"]["changes"]), out[4]
print("lsp navigation: direct from-import symbol identity passed")
PY
