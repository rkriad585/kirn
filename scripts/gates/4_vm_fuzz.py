#!/usr/bin/env python3
"""Deterministic randomized tree-walker/VM differential corpus.

The generated programs intentionally stay within the scalar expression subset
so this test stresses bytecode lowering and dispatch without depending on
network, filesystem, or scheduler timing.  Each seed produces a different
program, and both engines must agree on exit status and output.
"""

from __future__ import annotations

import concurrent.futures
import os
import random
import subprocess
import tempfile
from pathlib import Path


COUNT = int(os.environ.get("KIRN_VM_FUZZ_COUNT", "1000"))
ROOT = Path(__file__).resolve().parents[2]
RUNNER = Path(os.environ.get("KIRN_RUNNER", ROOT / "build" / "kirnrun"))
WATCH = int(os.environ.get("KIRN_VM_FUZZ_TIMEOUT", "30"))


def expr(rng: random.Random, depth: int) -> str:
    if depth <= 0:
        return str(rng.randint(-1000, 1000))
    left = expr(rng, depth - 1)
    right = expr(rng, depth - 1)
    op = rng.choice(("+", "-", "*", "%"))
    if op == "%":
        right = str(rng.randint(1, 1000))
    return f"({left} {op} {right})"


def program(seed: int) -> str:
    rng = random.Random(seed)
    terms = [expr(rng, rng.randint(2, 4)) for _ in range(rng.randint(2, 6))]
    total = " + ".join(terms)
    limit = rng.randint(1, 9)
    return f"""fn main() -> none {{
    var total: Int = 0;
    for i in 0..{limit} {{
        total += ({total}) % 97;
    }}
    print(total);
}}
"""


def run_one(item: tuple[int, Path]) -> tuple[int, str | None]:
    seed, path = item
    for attempt in range(3):
        outputs = []
        timed_out = False
        for extra in (("--no-vm",), ()):
            try:
                proc = subprocess.run(
                    [str(RUNNER), *extra, str(path)],
                    cwd=ROOT,
                    text=True,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    timeout=WATCH,
                    check=False,
                )
            except subprocess.TimeoutExpired:
                timed_out = True
                break
            outputs.append((proc.returncode, proc.stdout))
        if timed_out:
            continue
        if outputs[0] != outputs[1]:
            return seed, f"tree={outputs[0]!r} vm={outputs[1]!r}"
        return seed, None
    return seed, "timeout after 3 attempts"


def main() -> int:
    if COUNT < 1:
        raise SystemExit("KIRN_VM_FUZZ_COUNT must be positive")
    if not RUNNER.is_file():
        raise SystemExit(f"runner not found: {RUNNER}")
    with tempfile.TemporaryDirectory(prefix="kirn-vm-fuzz-") as tmp:
        root = Path(tmp)
        items = []
        for seed in range(COUNT):
            path = root / f"case-{seed}.kn"
            path.write_text(program(seed), encoding="utf-8")
            items.append((seed, path))
        failures = []
        # Keep enough parallelism to make the corpus affordable, while leaving
        # CPU and process-launch headroom for CTest/CI runners.
        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            for seed, error in pool.map(run_one, items):
                if error is not None:
                    failures.append((seed, error))
        if failures:
            for seed, error in failures[:5]:
                print(f"FAIL seed={seed}: {error}")
            print(f"VM fuzz: {COUNT - len(failures)} passed, {len(failures)} failed")
            return 1
    print(f"VM fuzz: {COUNT} randomized programs passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
