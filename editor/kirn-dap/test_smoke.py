#!/usr/bin/env python3
import json
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SERVER = os.path.join(ROOT, "editor", "kirn-dap", "src", "server.py")

def frame(value):
    body = json.dumps(value, separators=(",", ":")).encode()
    return b"Content-Length: " + str(len(body)).encode() + b"\r\n\r\n" + body

requests = b"".join([
    frame({"seq": 1, "type": "request", "command": "initialize", "arguments": {}}),
    frame({"seq": 2, "type": "request", "command": "launch", "arguments": {"program": "missing.kn"}}),
    frame({"seq": 3, "type": "request", "command": "setBreakpoints", "arguments": {"source": {"path": "missing.kn"}, "breakpoints": [{"line": 2}]}}),
    frame({"seq": 4, "type": "request", "command": "threads", "arguments": {}}),
    frame({"seq": 5, "type": "request", "command": "disconnect", "arguments": {}}),
])
proc = subprocess.run([sys.executable, SERVER], input=requests, stdout=subprocess.PIPE, check=True)
data = proc.stdout
messages = []
while data:
    head, data = data.split(b"\r\n\r\n", 1)
    length = int(next(x.split(b":", 1)[1] for x in head.split(b"\r\n") if x.lower().startswith(b"content-length:")))
    messages.append(json.loads(data[:length]))
    data = data[length:]
assert messages[0]["type"] == "response" and messages[0]["success"]
assert any(m.get("event") == "initialized" for m in messages)
assert any(m.get("body", {}).get("breakpoints", [{}])[0].get("verified") for m in messages if m.get("type") == "response" and "breakpoints" in m.get("body", {}))
assert any(m.get("body", {}).get("threads") for m in messages)
print("dap phase 0: transport and display-only session passed")
