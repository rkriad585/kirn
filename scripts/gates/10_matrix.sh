#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${KIRN_BUILD_DIR:-$ROOT/build}"
KIRN="$BUILD_DIR/kirn"
[ -x "$KIRN" ] || { echo "missing executable: $KIRN" >&2; exit 1; }

echo "=== gate 10b: cross-platform matrix contract ==="
python3 - "$ROOT" <<'PY'
from pathlib import Path
import os
import subprocess
import sys

root = Path(sys.argv[1])
build_dir = Path(os.environ.get("KIRN_BUILD_DIR", str(root / "build")))
if not build_dir.is_absolute():
    build_dir = root / build_dir
workflow = (root / ".github/workflows/release.yml").read_text()
installer = (root / "installer.sh").read_text()
presets = (root / "CMakePresets.json").read_text()
targets = {
    "windows-amd64", "windows-arm64", "linux-amd64", "linux-arm64",
    "darwin-amd64", "darwin-arm64",
}

listed = set()
target_binary = build_dir / ("kirn.exe" if os.name == "nt" else "kirn")
for line in subprocess.check_output([str(target_binary), "targets"], text=True).splitlines()[1:]:
    fields = line.split()
    if fields:
        listed.add(fields[0])
if listed != targets:
    raise SystemExit(f"target matrix mismatch: {sorted(listed)}")

for target in targets:
    if f"target: {target}" not in workflow:
        raise SystemExit(f"release workflow omits {target}")
for marker in (
    "Verify native target matches the runner",
    "Verify cross target architecture",
    "darwin-universal2",
    "SHA256SUMS",
):
    if marker not in workflow:
        raise SystemExit(f"release workflow omits {marker!r}")
for marker in ("darwin-universal2", "fallback_target"):
    if marker not in installer:
        raise SystemExit(f"installer omits {marker!r}")
for marker in ('"debug-ninja"', '"release-ninja"', '"debug-msvc"', '"release-msvc"'):
    if marker not in presets:
        raise SystemExit(f"CMakePresets.json omits {marker}")
print("matrix=6 targets workflow=verified installer=universal2+fallback presets=4")
PY
echo "GATE RESULT: cross-platform matrix contract passed"
