#!/usr/bin/env python3
"""Run every line of `just check` on its own and say how each ended.

`just check` stops at its first failure, so one failing step hides the ones after it. This runs each line of the
recipe whatever the others did: one log per step under the output directory, one line per step in `summary.txt` and
on the standard output. Exit 1 when a step failed.

Usage: steps.py <output-directory>
"""

from __future__ import annotations

import re
import subprocess
import sys
import time
from pathlib import Path


def steps_of(recipe: str) -> list[str]:
    """The command lines of a recipe as `just --show` prints it, a continued line joined to its first."""
    steps: list[str] = []
    pending = ""
    for line in recipe.splitlines():
        if not line.startswith("    "):
            continue  # the comment and the header
        text = line.strip()
        pending += text.removesuffix("\\").strip() + " "
        if not text.endswith("\\"):
            steps.append(pending.strip())
            pending = ""
    return steps


def main(argv: list[str]) -> int:
    out = Path(argv[0])
    out.mkdir(parents=True, exist_ok=True)
    shown = subprocess.run(["just", "--show", "check"], capture_output=True, text=True, check=False)
    if shown.returncode != 0:
        print(f"just --show check: {shown.stderr.strip()}", file=sys.stderr)
        return 2

    failed = 0
    with (out / "summary.txt").open("a") as summary:
        for number, step in enumerate(steps_of(shown.stdout), start=1):
            started = time.monotonic()
            done = subprocess.run(["bash", "-cu", step], capture_output=True, text=True, check=False)
            slug = re.sub(r"[^a-z0-9]+", "-", step.lower())[:40].strip("-")
            (out / f"{number:02d}-{slug}.log").write_text(done.stdout + done.stderr)
            line = f"exit {done.returncode}: {step[:100]} ({time.monotonic() - started:.0f} s)"
            print(line, flush=True)
            summary.write(line + "\n")
            failed += done.returncode != 0
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
