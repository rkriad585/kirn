#!/usr/bin/env bash
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
server="$root/build/kirn"
test -x "$server"

python3 - "$server" <<'PY'
import json
import subprocess
import sys

server = sys.argv[1]

def frame(value):
    body = json.dumps(value, separators=(",", ":")).encode()
    return b"Content-Length: " + str(len(body)).encode() + b"\r\n\r\n" + body

requests = b"".join([
    frame({"jsonrpc":"2.0", "id":"hello", "method":"initialize", "params":{"rootUri":"file:///tmp"}}),
    frame({"jsonrpc":"2.0", "method":"initialized", "params":{}}),
    frame({"jsonrpc":"2.0", "id":7, "method":"unknown/test", "params":{}}),
    frame({"jsonrpc":"2.0", "id":8, "method":"shutdown", "params":None}),
    frame({"jsonrpc":"2.0", "method":"exit", "params":None}),
])

proc = subprocess.run([server, "lsp", "--stdio"], input=requests, stdout=subprocess.PIPE,
                      stderr=subprocess.PIPE, check=False)
if proc.returncode != 0:
    raise SystemExit(f"lsp exited {proc.returncode}: {proc.stderr.decode()}")

data = proc.stdout
messages = []
while data:
    head, data = data.split(b"\r\n\r\n", 1)
    length = int(next(x.split(b":", 1)[1] for x in head.split(b"\r\n")
                      if x.lower().startswith(b"content-length:")))
    messages.append(json.loads(data[:length]))
    data = data[length:]

assert messages[0]["id"] == "hello"
assert messages[0]["result"]["capabilities"]["textDocumentSync"]["change"] == 2
assert messages[1]["method"] == "client/registerCapability"
assert messages[2]["id"] == 7 and messages[2]["error"]["code"] == -32601
assert messages[3] == {"jsonrpc":"2.0", "id":8, "result":None}
assert len(messages) == 4
print("lsp phase 0: transport and client registration passed")
PY
