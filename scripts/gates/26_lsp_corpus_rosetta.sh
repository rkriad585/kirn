#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" "$root/build/kirncheck" "$root" <<'PY'
import json, pathlib, re, subprocess, sys

server, checker, root = sys.argv[1], sys.argv[2], pathlib.Path(sys.argv[3])
files = sorted(set((root / "tests" / "negative").glob("*.kn")) |
               set((root / "examples").glob("*.kn")) |
               set((root / "stdlib").rglob("*.kn")))

def frame(value):
    body = json.dumps(value, separators=(",", ":")).encode()
    return b"Content-Length: " + str(len(body)).encode() + b"\r\n\r\n" + body

requests = [frame({"jsonrpc":"2.0", "id":1, "method":"initialize",
                   "params":{"rootUri":"file://" + str(root)}})]
for path in files:
    requests.append(frame({"jsonrpc":"2.0", "method":"textDocument/didOpen",
                           "params":{"textDocument":{"uri":"file://" + str(path),
                           "languageId":"kirn", "version":1,
                           "text":path.read_text()}}}))
requests += [frame({"jsonrpc":"2.0", "id":999, "method":"shutdown"}),
             frame({"jsonrpc":"2.0", "method":"exit"})]
wire = subprocess.run([server, "lsp"], input=b"".join(requests),
                      stdout=subprocess.PIPE, check=False).stdout
lsp = {}
while wire:
    headers, wire = wire.split(b"\r\n\r\n", 1)
    length = int(next(x.split(b":", 1)[1] for x in headers.split(b"\r\n")
                      if x.lower().startswith(b"content-length:")))
    message = json.loads(wire[:length]); wire = wire[length:]
    if message.get("method") == "textDocument/publishDiagnostics":
        params = message["params"]
        lsp[params["uri"]] = {(d["range"]["start"]["line"] + 1,
                               d["range"]["start"]["character"] + 1,
                               d["message"]) for d in params["diagnostics"]}

diagnostic_line = re.compile(r":(\d+):(\d+): (?:error|warning(?:\[[^]]+\])?): (.*)$")
for path in files:
    cli = subprocess.run([checker, str(path)], stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True, check=False).stdout
    expected = set()
    for line in cli.splitlines():
        match = diagnostic_line.search(line)
        if match:
            line = int(match.group(1)) or 1
            column = int(match.group(2)) or 1
            expected.add((line, column, match.group(3)))
    actual = lsp.get("file://" + str(path), set())
    if actual != expected:
        raise SystemExit(f"rosetta mismatch: {path}\nLSP={sorted(actual)}\nCLI={sorted(expected)}")
print(f"lsp corpus rosetta: {len(files)} files matched kirncheck diagnostics")
PY
