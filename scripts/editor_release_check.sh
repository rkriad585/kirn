#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$root"
node editor/tools/generate.mjs --check
node editor/test/run.mjs
python3 editor/kirn-dap/test_smoke.py
python3 - <<'PY'
import json
import pathlib
for path in ["editor/micro/settings.json", "editor/jetbrains/syntaxes/kirn.tmLanguage.json"]:
    json.loads(pathlib.Path(path).read_text())
print("editor JSON: ok")
PY
git diff --check
echo "editor release checks: passed"
