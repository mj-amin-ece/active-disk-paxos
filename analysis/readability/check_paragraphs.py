#!/usr/bin/env python3
"""The paragraph check: a function body keeps no long run of lines without a blank line.

A body reads as steps with a blank line between them. A body that runs on for a screen without one hides its steps,
and the formatter cannot put the blank lines in: only a person knows where a step ends. This check refuses a body
with more than `MAX_RUN` lines in a row between its braces.

Usage: check_paragraphs.py [--root DIR] [TARGET ...]

- no argument: the entries of `enabled.py` and the three test entries.
- TARGET: an entry (`utils`, `examples`, `tests`, ...) or a file.

What counts as a line of a run: every line that is not blank, comments included, since a comment does not separate
two steps for the eye. Two kinds of line are skipped, neither counted nor ending a run:

- a `case` or `default` line: a `switch` of one-line cases is a table and reads best tight;
- the lines of a string literal that spans several lines: a blank line there would change the text.

A lambda is read with the function around it. Declarations outside a function are not bodies.

The files are parsed through libclang, as the comment check parses them: a text match cannot tell a body from an
initializer. One line per finding, `path:line: paragraph: N lines without a blank line in `name` (at most 25)`, the
line being the first of the run. Exit 1 when there is any.

Tests: test_check_paragraphs.py.
"""

from __future__ import annotations

import argparse
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from check_comments import parse_args, parse_args_for
from clang_binding import ci
from enabled import ENABLED, TEST_ENTRIES
from enabled import files_of as enabled_files

ROOT = Path(__file__).resolve().parents[2]
# The most lines a body may keep in a row without a blank line.
MAX_RUN = 25
# A parse holds a few hundred megabytes: the pool stays small, as the bit-operation check's does.
WORKERS = 4
FUNCTIONS = frozenset(
    {
        ci.CursorKind.FUNCTION_DECL,
        ci.CursorKind.CXX_METHOD,
        ci.CursorKind.CONSTRUCTOR,
        ci.CursorKind.DESTRUCTOR,
        ci.CursorKind.FUNCTION_TEMPLATE,
        ci.CursorKind.CONVERSION_FUNCTION,
    }
)


def _string_lines(unit: ci.TranslationUnit, body: ci.Cursor) -> set[int]:
    """The lines a multi-line string literal of the body covers after its first: skipped by the count."""
    skipped: set[int] = set()
    for token in unit.get_tokens(extent=body.extent):
        if token.kind == ci.TokenKind.LITERAL and token.extent.end.line > token.extent.start.line:
            skipped.update(range(token.extent.start.line + 1, token.extent.end.line + 1))
    return skipped


def _longest_run(lines: list[str], first: int, last: int, skipped: set[int]) -> tuple[int, int]:
    """The longest run of counted lines among the lines `first`..`last` (1-based), as (its first line, its length)."""
    longest = start_of_longest = run = start = 0
    for number in range(first, last + 1):
        text = lines[number - 1].strip()
        if number in skipped or text.startswith(("case ", "default:")):
            continue
        if not text:
            run = 0
            continue
        if run == 0:
            start = number
        run += 1
        if run > longest:
            longest, start_of_longest = run, start
    return start_of_longest, longest


def long_runs(path: Path, args: list[str]) -> list[tuple[int, int, str]]:
    """The bodies of `path` with a run over `MAX_RUN`, as (the run's first line, its length, the function's name)."""
    target = path.resolve()
    lines = path.read_text().split("\n")
    unit = ci.Index.create().parse(str(target), args=parse_args_for(path, args))
    found: set[tuple[int, int, str]] = set()

    def visit(node: ci.Cursor) -> None:
        for cursor in node.get_children():
            if cursor.location.file is None or Path(cursor.location.file.name).resolve() != target:
                continue
            if cursor.kind in FUNCTIONS and cursor.is_definition():
                body = next((c for c in cursor.get_children() if c.kind == ci.CursorKind.COMPOUND_STMT), None)
                if body is not None and body.extent.end.line - body.extent.start.line - 1 > MAX_RUN:
                    first, last = body.extent.start.line + 1, body.extent.end.line - 1
                    start, length = _longest_run(lines, first, last, _string_lines(unit, body))
                    if length > MAX_RUN:
                        found.add((start, length, cursor.spelling))
            visit(cursor)

    visit(unit.cursor)
    return sorted(found)


def _shown(path: Path, root: Path) -> str:
    """The path as a finding prints it: relative to the repository when it is inside it."""
    resolved = path.resolve()
    return str(resolved.relative_to(root)) if resolved.is_relative_to(root) else str(path)


def _findings_of(path: Path, args: list[str], root: Path) -> list[str]:
    return [
        f"{_shown(path, root)}:{line}: paragraph: {length} lines without a blank line in `{name}` (at most {MAX_RUN})"
        for line, length, name in long_runs(path, args)
    ]


def check(paths: list[Path], args: list[str], root: Path = ROOT) -> list[str]:
    """Every finding of the files, in file order."""
    if len(paths) <= 1:
        return [line for path in paths for line in _findings_of(path, args, root)]
    with ProcessPoolExecutor(max_workers=WORKERS) as pool:
        per_file = pool.map(_findings_of, paths, [args] * len(paths), [root] * len(paths))
        return [line for lines in per_file for line in lines]


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="the paragraph check: no long run of lines in a function body")
    _ = parser.add_argument("--root", type=Path, default=ROOT, help="the repository root (the tests use a copy)")
    _ = parser.add_argument("targets", nargs="*", help="entries (utils, examples, tests, ...) or files")
    options = parser.parse_args(argv)
    root = Path(options.root)
    args = parse_args()
    if root != ROOT:
        args = [a if not a.startswith(f"-I{ROOT / 'include'}") else f"-I{root / 'include'}" for a in args]
    files = [Path(t) for t in options.targets if t.endswith((".h", ".cpp", ".c"))]
    entries = [t for t in options.targets if not t.endswith((".h", ".cpp", ".c"))]
    if not options.targets:
        entries = ENABLED + TEST_ENTRIES
    findings = check(files + enabled_files(root, entries), args, root.resolve())
    for line in findings:
        print(line)
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
