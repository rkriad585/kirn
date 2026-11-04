#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" <<'PY'
import json, subprocess, sys

def frame(x):
    b = json.dumps(x, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(b) + b

uri = "file:///watched.kn"
req = b"".join([
    frame({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}),
    frame({"jsonrpc":"2.0","method":"initialized","params":{}}),
    frame({"jsonrpc":"2.0","method":"workspace/didChangeWatchedFiles","params":{"changes":[{"uri":uri,"type":2}]}}),
    frame({"jsonrpc":"2.0","id":2,"method":"shutdown"}), frame({"jsonrpc":"2.0","method":"exit"}),
])
p = subprocess.run([sys.argv[1], "lsp"], input=req, stdout=subprocess.PIPE, check=False)
data = p.stdout
messages = []
while data:
    h, data = data.split(b"\r\n\r\n", 1)
    n = int(next(x.split(b":", 1)[1] for x in h.split(b"\r\n") if x.lower().startswith(b"content-length:")))
    messages.append(json.loads(data[:n])); data = data[n:]
registration = next(m for m in messages if m.get("method") == "client/registerCapability")
watcher = registration["params"]["registrations"][0]
assert watcher["method"] == "workspace/didChangeWatchedFiles"
assert watcher["registerOptions"]["watchers"][0]["globPattern"] == "**/*.kn"
print("lsp workspace watching: client registration passed")
PY
