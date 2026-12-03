#!/usr/bin/env python3
"""Cross-platform customer-journey smoke test for the Kirn package workflow."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def run(kirn: Path, cwd: Path, *args: str, env: dict[str, str] | None = None) -> str:
    merged = os.environ.copy()
    if env:
        merged.update(env)
    result = subprocess.run(
        [str(kirn), *args], cwd=cwd, env=merged, text=True,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False,
    )
    if result.returncode != 0:
        raise RuntimeError(
            f"kirn {' '.join(args)} failed with {result.returncode}:\n{result.stdout}"
        )
    return result.stdout


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--kirn", required=True, type=Path)
    args = parser.parse_args()
    kirn = args.kirn.resolve()

    with tempfile.TemporaryDirectory(prefix="kirn-cje-") as raw:
        root = Path(raw)
        run(kirn, root, "new", "pat", "greet")
        pat = root / "greet"
        (pat / "code" / "pin.kn").write_text(
            'pub fn hello(who: Str) -> Str { return "hello " + who + "!"; }\n',
            encoding="utf-8",
        )
        run(kirn, pat, "build")

        cache = root / "cache"
        registry = root / "registry"
        run(kirn, pat, "publish", env={
            "KIRNCACHE": str(cache),
            "KIRN_PUBLISH_DIR": str(registry),
        })
        artifacts = sorted(cache.glob("*.pat"))
        if len(artifacts) != 1:
            raise RuntimeError(f"expected one published .pat, found {artifacts}")

        run(kirn, root, "new", "consumer")
        consumer = root / "consumer"
        run(kirn, consumer, "install", str(artifacts[0]))
        (consumer / "code" / "main.kn").write_text(
            "import greet;\n"
            'fn main() -> none { print(greet.hello("world")); }\n',
            encoding="utf-8",
        )
        run(kirn, consumer, "build")
        run(kirn, consumer, "test", ".")
        run(kirn, consumer, "bench", ".", "1")
        output = run(kirn, consumer, "run", str(consumer))
        if "hello world!" not in output:
            raise RuntimeError(f"consumer output missing greeting:\n{output}")

        lock = (consumer / "kirn.lock").read_text(encoding="utf-8")
        if 'source = "pat"' not in lock or "checksum = \"" not in lock:
            raise RuntimeError("consumer lockfile lacks Pat provenance/checksum")

    print("CJE smoke: new -> install -> build -> test -> bench -> publish/consume passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
