#!/usr/bin/env python3
"""Dependency-free DAP adapter; breakpoints are display-only until VM hooks exist."""
from __future__ import annotations
import json
import os
import subprocess
import sys

class Session:
    def __init__(self):
        self.seq = 1
        self.program = ""
        self.process = None
        self.breakpoints = {}

    def send(self, body):
        raw = json.dumps(body, separators=(",", ":")).encode()
        sys.stdout.buffer.write(b"Content-Length: " + str(len(raw)).encode() + b"\r\n\r\n" + raw)
        sys.stdout.buffer.flush()

    def response(self, request, body):
        self.send({"seq": self.seq, "type": "response", "request_seq": request["seq"], "success": True, **body})
        self.seq += 1

    def event(self, name, body=None):
        self.send({"seq": self.seq, "type": "event", "event": name, "body": body or {}})
        self.seq += 1

    def handle(self, request):
        command = request.get("command")
        args = request.get("arguments") or {}
        if command == "initialize":
            self.response(request, {"body": {"supportsConfigurationDoneRequest": True, "supportsTerminateRequest": True, "supportsStepIn": False, "supportsStepOver": False, "supportsStepOut": False}})
            self.event("initialized")
        elif command == "launch":
            self.program = str(args.get("program", ""))
            self.response(request, {"body": {}})
        elif command == "setBreakpoints":
            source = str((args.get("source") or {}).get("path", ""))
            lines = [int(item.get("line", 0)) for item in args.get("breakpoints", [])]
            self.breakpoints[source] = lines
            self.response(request, {"body": {"breakpoints": [{"verified": True, "line": line} for line in lines]}})
        elif command == "configurationDone":
            self.response(request, {"body": {}})
            self.event("output", {"category": "console", "output": "Kirn DAP: runtime pause hooks unavailable; breakpoints are display-only.\n"})
            self.run(args)
        elif command == "threads":
            self.response(request, {"body": {"threads": [{"id": 1, "name": "kirn-main"}]}})
        elif command == "stackTrace":
            self.response(request, {"body": {"stackFrames": [], "totalFrames": 0}})
        elif command in ("scopes", "variables"):
            self.response(request, {"body": {"scopes" if command == "scopes" else "variables": []}})
        elif command in ("disconnect", "terminate"):
            self.stop()
            self.response(request, {"body": {}})
            return False
        else:
            self.send({"seq": self.seq, "type": "response", "request_seq": request["seq"], "success": False, "command": command, "message": "Unsupported Kirn DAP request"})
            self.seq += 1
        return True

    def run(self, args):
        if not self.program:
            self.event("output", {"category": "stderr", "output": "Kirn DAP: launch requires program.\n"})
            self.event("terminated")
            return
        command = [os.environ.get("KIRN_BIN", "kirn"), "run", self.program, *map(str, args.get("args", []))]
        try:
            self.process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            out, err = self.process.communicate()
            if out: self.event("output", {"category": "stdout", "output": out.decode(errors="replace")})
            if err: self.event("output", {"category": "stderr", "output": err.decode(errors="replace")})
            self.event("exited", {"exitCode": self.process.returncode})
            self.event("terminated")
        except OSError as exc:
            self.event("output", {"category": "stderr", "output": f"Kirn DAP launch failed: {exc}\n"})
            self.event("terminated")

    def stop(self):
        if self.process and self.process.poll() is None: self.process.terminate()

def main():
    session = Session()
    stream = sys.stdin.buffer
    while True:
        header = stream.readline()
        if not header: return 0
        if not header.lower().startswith(b"content-length:"): continue
        length = int(header.split(b":", 1)[1].strip())
        while stream.readline() not in (b"\r\n", b"\n"): pass
        if not session.handle(json.loads(stream.read(length))): return 0

if __name__ == "__main__": raise SystemExit(main())
