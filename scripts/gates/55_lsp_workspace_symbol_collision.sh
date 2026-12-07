#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
python3 - "$root/build/kirn" <<'PY'
import json, pathlib, subprocess, sys, tempfile

def frame(value):
    body = json.dumps(value, separators=(",", ":")).encode()
    return b"Content-Length: %d\r\n\r\n" % len(body) + body

with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory)
    for folder, value in (("one", "1"), ("two", "2")):
        path = root / folder; path.mkdir()
        (path / "alpha.kn").write_text(
            f"pub fn duplicate_{value}() -> none {{ print({value}); }}\n")
    requests = [frame({"jsonrpc":"2.0", "id":1, "method":"initialize",
                       "params":{"rootUri":"file://" + str(root)}}),
                frame({"jsonrpc":"2.0", "id":2, "method":"workspace/symbol",
                       "params":{"query":"duplicate"}}),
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
        if value.get("id") == 2: result = value["result"]
    assert {item["name"] for item in result} == {"duplicate_1", "duplicate_2"}, result
    assert {pathlib.Path(item["location"]["uri"]).parent.name for item in result} == {"one", "two"}, result
    assert len({item["containerName"] for item in result}) == 2, result
print("lsp workspace symbols: same-basename modules retained")
PY
