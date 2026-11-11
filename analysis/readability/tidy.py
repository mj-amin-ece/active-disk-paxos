#!/usr/bin/env python3
"""The lint: clang-tidy over the units of the compile database, in parallel.

Usage: tidy.py [FILE ...]

- no argument: every unit of the tree (`src/`, `examples/`, `tests/`) in `build/debug/compile_commands.json`.
- FILE: these files, where the database has them. A file without a compile command is skipped: a BPF program, the
  install consumer, a frozen copy, a fixture. clang-tidy cannot lint what it cannot compile.

One clang-tidy process per unit, as many at once as the host has cores. A process reads the configuration nearest to
its unit: the root `.clang-tidy`, or the tests' own. Every enabled check is an error, so a unit with a finding prints
it and the run exits 1. The run starts with `--verify-config`: a check or an option the lint does not know ends it.

The pre-push hook `clang-tidy` runs this with the lint it pins, and `just tidy` runs the hook over every file. Run
directly, the script takes the `clang-tidy` on `PATH`.
"""

from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DATABASE = Path("build") / "debug" / "compile_commands.json"
TREE = ("src/", "examples/", "tests/")
# clang-tidy's count of what it printed, on stderr: noise beside the findings themselves.
COUNT_LINE = re.compile(r"^\d+ (warning|error)s?( and \d+ errors?)? generated\.$")


def units_of(database: list[dict], root: Path, files: list[str] | None = None) -> list[str]:
    """The units to lint, relative to `root`: the database's sources under the tree, or those of `files` among them."""
    prefix = str(root) + "/"
    known = {entry["file"][len(prefix) :] for entry in database if entry["file"].startswith(prefix)}
    known = {unit for unit in known if unit.startswith(TREE)}
    if files is None:
        return sorted(known)
    return sorted(known & {str(Path(name)) for name in files})


def lint(clang_tidy: str, root: Path, unit: str) -> tuple[str, int, str]:
    """One unit's verdict: its exit code and what it printed, without the count lines."""
    done = subprocess.run(
        [clang_tidy, "--quiet", "-p", str(root / DATABASE.parent), unit],
        cwd=root,
        capture_output=True,
        text=True,
        check=False,
    )
    errors = "\n".join(line for line in done.stderr.splitlines() if not COUNT_LINE.match(line))
    return unit, done.returncode, (done.stdout + errors).strip()


def config_errors(clang_tidy: str, root: Path) -> str:
    """What `--verify-config` says of the root configuration: a check or an option the lint does not know. Empty when
    the configuration is sound. A plain run ignores both, so a stale name would otherwise stay unseen."""
    done = subprocess.run([clang_tidy, "--verify-config"], cwd=root, capture_output=True, text=True, check=False)
    said = (done.stdout + done.stderr).strip()
    return "" if "No config errors detected." in said else said


def main(argv: list[str], root: Path = ROOT) -> int:
    database = root / DATABASE
    if not database.exists():
        print(f"{DATABASE} is missing: configure the debug preset first (cmake --preset debug)", file=sys.stderr)
        return 2
    clang_tidy = shutil.which("clang-tidy")
    if clang_tidy is None:
        print("clang-tidy is not on PATH: run the lint through `just tidy`, which brings its own", file=sys.stderr)
        return 2
    if errors := config_errors(clang_tidy, root):
        print(f"the lint's configuration is not sound:\n{errors}", file=sys.stderr)
        return 2

    units = units_of(json.loads(database.read_text()), root, argv or None)
    with ThreadPoolExecutor(max_workers=os.cpu_count()) as pool:
        verdicts = list(pool.map(lambda unit: lint(clang_tidy, root, unit), units))

    failed = [verdict for verdict in verdicts if verdict[1] != 0]
    for _, _, output in failed:
        print(output)
    if failed:
        print(f"clang-tidy: {len(failed)} of {len(units)} units have findings", file=sys.stderr)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
