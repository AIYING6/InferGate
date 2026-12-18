#!/usr/bin/env python3
"""Record POSIX executable modes for repository shell scripts in Git's index.

This helper is mainly for a source snapshot imported on Windows, where NTFS/ZIP
extraction does not preserve POSIX executable bits. Run it after `git add -A`
and before the first commit. It changes only Git index modes; it does not invent
or rewrite commit history.
"""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


def run_git(*args: str, check: bool = True) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["git", *args],
        cwd=ROOT,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=check,
    )


def main() -> None:
    try:
        if run_git("rev-parse", "--is-inside-work-tree", check=False).stdout.strip() != "true":
            raise RuntimeError("not inside a Git work tree")
    except OSError as exc:
        raise SystemExit(f"ERROR: git is not available: {exc}") from exc
    except RuntimeError as exc:
        raise SystemExit(f"ERROR: {exc}; run `git init` first") from exc

    scripts = sorted(
        path.relative_to(ROOT).as_posix()
        for path in (ROOT / "scripts").glob("*.sh")
        if path.is_file()
    )
    if not scripts:
        raise SystemExit("ERROR: no scripts/*.sh files found")

    tracked = set(
        line.strip()
        for line in run_git("ls-files", "--", *scripts).stdout.splitlines()
        if line.strip()
    )
    missing = [path for path in scripts if path not in tracked]
    if missing:
        preview = ", ".join(missing[:5])
        suffix = " ..." if len(missing) > 5 else ""
        raise SystemExit(
            "ERROR: shell scripts are not in the Git index; run `git add -A` first. "
            f"Missing: {preview}{suffix}"
        )

    # Keep the command below independent of host filesystem mode. Git records
    # 100755 directly in the index even when the working tree is on Windows.
    batch_size = 100
    for start in range(0, len(scripts), batch_size):
        batch = scripts[start : start + batch_size]
        run_git("update-index", "--chmod=+x", "--", *batch)

    staged = run_git("ls-files", "--stage", "--", *scripts).stdout.splitlines()
    bad = []
    for line in staged:
        if "\t" not in line:
            continue
        metadata, relative = line.split("\t", 1)
        mode = metadata.split()[0]
        if relative.endswith(".sh") and mode != "100755":
            bad.append(f"{relative} ({mode})")
    if bad:
        raise SystemExit("ERROR: failed to record executable mode: " + ", ".join(bad))

    print(f"GIT_SHELL_MODES_READY count={len(scripts)} mode=100755")


if __name__ == "__main__":
    main()
