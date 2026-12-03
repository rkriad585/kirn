#!/usr/bin/env python3
"""Audit independent Kirn projects without modifying them.

An adoption count is only meaningful for projects that have their own manifest
and are not examples, tools, or another checkout of the Kirn repository. The
auditor reports those rules explicitly and performs read-only entry-file checks
when a Kirn binary is supplied.
"""

from __future__ import annotations

import argparse
import json
import subprocess
from pathlib import Path


def git_root(path: Path) -> Path | None:
    try:
        value = subprocess.check_output(
            ["git", "-C", str(path), "rev-parse", "--show-toplevel"],
            text=True,
            stderr=subprocess.DEVNULL,
        ).strip()
    except (OSError, subprocess.CalledProcessError):
        return None
    return Path(value).resolve()


def git_remote(path: Path) -> str:
    try:
        return subprocess.check_output(
            ["git", "-C", str(path), "config", "--get", "remote.origin.url"],
            text=True,
            stderr=subprocess.DEVNULL,
        ).strip()
    except (OSError, subprocess.CalledProcessError):
        return ""


def canonical_remote(value: str) -> str:
    value = value.strip().lower()
    if value.endswith(".git"):
        value = value[:-4]
    return value.rstrip("/")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("roots", nargs="+", type=Path, help="directories to scan")
    parser.add_argument("--kirn", type=Path, help="optional kirn binary for read-only checks")
    parser.add_argument("--json", action="store_true", help="emit machine-readable output")
    args = parser.parse_args()

    own_root = Path(__file__).resolve().parents[1]
    own_remote = canonical_remote(git_remote(own_root))
    projects: dict[Path, dict[str, object]] = {}
    for raw_root in args.roots:
        root = raw_root.expanduser().resolve()
        if not root.is_dir():
            continue
        for manifest in root.rglob("kirn.toml"):
            project = manifest.parent.resolve()
            if project == own_root or own_root in project.parents:
                continue
            if project in projects:
                continue
            repo = git_root(project)
            if repo == own_root:
                continue
            remote = canonical_remote(git_remote(project)) if repo else ""
            if own_remote and remote and remote == own_remote:
                continue
            entry = next(
                (p for p in (project / "code/main.kn", project / "main.kn", project / "code/pin.kn") if p.is_file()),
                None,
            )
            item: dict[str, object] = {
                "path": str(project),
                "repository": str(repo) if repo else "",
                "remote": remote,
                "entry": str(entry) if entry else "",
                "check": "not-run",
            }
            if args.kirn and entry:
                result = subprocess.run(
                    [str(args.kirn.resolve()), "check", str(entry)],
                    cwd=project,
                    text=True,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    check=False,
                )
                item["check"] = "pass" if result.returncode == 0 else "fail"
                if result.returncode != 0:
                    item["diagnostic"] = result.stdout[-2000:]
            projects[project] = item

    result = {
        "independent_projects": len(projects),
        "projects": sorted(projects.values(), key=lambda item: str(item["path"])),
        "target": 25,
        "target_met": len(projects) >= 25,
    }
    if args.json:
        print(json.dumps(result, indent=2, sort_keys=True))
    else:
        print(f"independent Kirn projects: {result['independent_projects']} / 25")
        for item in result["projects"]:
            print(f"- {item['path']} [{item['check']}] {item['remote']}")
        if not projects:
            print("No independent projects found; internal examples and duplicate Kirn checkouts are excluded.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
