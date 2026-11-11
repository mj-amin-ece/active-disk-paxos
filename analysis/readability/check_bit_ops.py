#!/usr/bin/env python3
"""The bit-operation check: every integer bit operation says what it computes.

The operations are every integer shift, mask, xor, or and not, and every multiplication by a literal outside the
magic-number list. One is explained by a comment on its line or the line above, or by sitting in a function with a doc
block. A text match cannot tell a shift from a stream insertion or a template closer, so this is a libclang pass over
the tree, as the comment check is.

Usage: check_bit_ops.py [--report] [--root DIR] [PATH ...]

- no path: every header and source of `include/`, `src/`, `examples/` and `tests/`.
- PATH: a file or a directory.
- `--report`: one line per top-level directory with its count, in place of the findings; the exit code is the same.
- `--root DIR`: the repository root (the tests use a copy).

Prints one `path:line: bit-op: <operator> without a comment or a documented function` per finding. Exits 1 when a
finding is in an enforced entry (`hygiene_scope.BIT_OPS_ENFORCED`, or `HYGIENE_BIT_OPS_ENFORCED` in the environment),
0 otherwise.
"""

from __future__ import annotations

import argparse
import os
import sys
from collections import Counter
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_comments import parse_args
from clang_binding import ci, doc_comment
from hygiene_scope import BIT_OPS_ENFORCED, ROOT, enforced_dirs, is_enforced, is_excluded

BIT_OPERATORS = {"<<", ">>", "^", "&", "|", "~", "<<=", ">>=", "^=", "&=", "|="}
MAGIC_NUMBERS = {0, 1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096}
INTEGER_KINDS = {
    ci.TypeKind.CHAR_U,
    ci.TypeKind.UCHAR,
    ci.TypeKind.CHAR16,
    ci.TypeKind.CHAR32,
    ci.TypeKind.USHORT,
    ci.TypeKind.UINT,
    ci.TypeKind.ULONG,
    ci.TypeKind.ULONGLONG,
    ci.TypeKind.UINT128,
    ci.TypeKind.CHAR_S,
    ci.TypeKind.SCHAR,
    ci.TypeKind.WCHAR,
    ci.TypeKind.SHORT,
    ci.TypeKind.INT,
    ci.TypeKind.LONG,
    ci.TypeKind.LONGLONG,
    ci.TypeKind.INT128,
}
FUNCTIONS = {
    ci.CursorKind.FUNCTION_DECL,
    ci.CursorKind.CXX_METHOD,
    ci.CursorKind.CONSTRUCTOR,
    ci.CursorKind.FUNCTION_TEMPLATE,
    ci.CursorKind.CONVERSION_FUNCTION,
}
# A parse of one test unit holds 240 to 350 MB. Sixteen workers beside the four test VMs fill a 23 GB host, and the
# run is killed. So the pool is bounded, and the check takes minutes instead of one.
MAX_WORKERS = 4


def worker_count() -> int:
    """The pool's size: the host's cores, at most MAX_WORKERS."""
    return max(1, min(os.cpu_count() or 1, MAX_WORKERS))


OPERATOR_KINDS = {
    ci.CursorKind.BINARY_OPERATOR,
    ci.CursorKind.COMPOUND_ASSIGNMENT_OPERATOR,
    ci.CursorKind.UNARY_OPERATOR,
}


def is_integer(cursor: ci.Cursor) -> bool:
    return cursor.type.get_canonical().kind in INTEGER_KINDS


def operator_of(cursor: ci.Cursor) -> ci.Token | None:
    """The operator token of a binary, compound or unary operator cursor: the punctuation between (or before) its operands."""
    children = list(cursor.get_children())
    tokens = list(cursor.get_tokens())
    if cursor.kind == ci.CursorKind.UNARY_OPERATOR:
        # Of the unary operators only `~` is a bit operation: `&x` takes an address, `-x` and `!x` are arithmetic and logic.
        return tokens[0] if tokens and tokens[0].spelling == "~" else None
    if len(children) != 2:
        return None
    left_end, right_start = children[0].extent.end.offset, children[1].extent.start.offset
    for token in tokens:
        if left_end <= token.location.offset < right_start and token.kind == ci.TokenKind.PUNCTUATION:
            return token

    # Inside a macro's argument the extents of the operator and of its operands collapse onto the macro's name, and
    # the tokens alone keep their places. The operator is then the token after the left operand's.
    after_left = len(list(children[0].get_tokens()))
    if 0 < after_left < len(tokens) and tokens[after_left].kind == ci.TokenKind.PUNCTUATION:
        return tokens[after_left]
    return None


def literal_value(cursor: ci.Cursor) -> int | None:
    """The value of an integer literal, through the implicit casts clang wraps it in; None for anything else."""
    node = cursor
    while node.kind != ci.CursorKind.INTEGER_LITERAL:
        children = list(node.get_children())
        if len(children) != 1:
            return None
        node = children[0]
    tokens = list(node.get_tokens())
    if not tokens:
        return None
    try:
        return int(tokens[0].spelling.rstrip("uUlLzZ"), 0)
    except ValueError:
        return None


def explained(lines: list[str], line: int, function: ci.Cursor | None) -> bool:
    """A comment on the operator's line or the line above, or an enclosing function with a doc block."""
    for index in (line - 1, line - 2):
        if 0 <= index < len(lines) and ("//" in lines[index] or "/*" in lines[index]):
            return True
    return function is not None and bool(doc_comment(function))


def written_in(token: ci.Token, target: Path) -> bool:
    """Whether the token is spelled in the file `target`, a resolved path."""
    spelled = token.location.file
    return spelled is not None and Path(spelled.name).resolve() == target


def findings_of(path: Path, args: list[str], root: Path = ROOT) -> list[tuple[int, str]]:
    """Every (line, operator) of the file's unexplained bit operations."""
    index = ci.Index.create()
    unit = index.parse(str(path), args=args)
    lines = path.read_text(errors="replace").split("\n")
    target = path.resolve()
    out: list[tuple[int, str]] = []

    def visit(cursor: ci.Cursor, function: ci.Cursor | None) -> None:
        if cursor.location.file is not None and Path(cursor.location.file.name).resolve() != target:
            return
        if cursor.kind in FUNCTIONS:
            function = cursor
        children = list(cursor.get_children())
        # The operands are read first, because tokenizing the extent of an operator is the costly step. Only an
        # operator on integers can be a bit operation (a stream insertion, a pointer or a bool is not).
        if cursor.kind in OPERATOR_KINDS and children and all(is_integer(c) for c in children):
            token = operator_of(cursor)
            # An operation is judged where it is written. The operator a macro of another header brings (the mask
            # under `WIFEXITED`) is written there, and its cursor alone sits in this file.
            if token is not None and written_in(token, target):
                op, line = token.spelling, token.location.line
                if op in BIT_OPERATORS:
                    if not explained(lines, line, function):
                        out.append((line, op))
                elif op == "*" and len(children) == 2:
                    values = [literal_value(c) for c in children]
                    if any(v is not None and v not in MAGIC_NUMBERS for v in values) and not explained(
                        lines, line, function
                    ):
                        out.append((line, op))
        for child in children:
            visit(child, function)

    visit(unit.cursor, None)
    return sorted(set(out))  # a macro may expand its argument more than once


def _relative(path: Path, root: Path) -> str:
    try:
        return str(path.resolve().relative_to(root.resolve()))
    except ValueError:
        return str(path)


def files_of(targets: list[Path], root: Path) -> list[Path]:
    """The headers and sources under the targets, or of the four code directories; the excluded trees skipped below a
    target but never a target itself."""
    out: list[Path] = []
    for target in targets or [root / d for d in ("include", "src", "examples", "tests")]:
        if target.is_dir():
            out += sorted(
                p
                for p in target.rglob("*")
                if p.suffix in (".h", ".cpp") and not (is_excluded(p, root) and not is_excluded(target, root))
            )
        elif target.is_file():
            out.append(target)
    return out


def _file_findings(path: Path, args: list[str], root: Path) -> list[str]:
    return [
        f"{_relative(path, root)}:{line}: bit-op: {op} without a comment or a documented function"
        for line, op in findings_of(path, args, root)
    ]


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="the bit-operation check: every integer bit operation says what it computes"
    )
    parser.add_argument(
        "--report", action="store_true", help="counts per top-level directory; exit 1 on an enforced finding"
    )
    parser.add_argument("--root", type=Path, default=ROOT, help="the repository root (the tests use a copy)")
    parser.add_argument(
        "targets", nargs="*", type=Path, help="files or directories; none: include, src, examples, tests"
    )
    options = parser.parse_args(argv)
    root = options.root
    args = parse_args()
    paths = files_of(options.targets, root)
    enforced = enforced_dirs(BIT_OPS_ENFORCED, "HYGIENE_BIT_OPS_ENFORCED")
    if len(paths) <= 1:
        per_file = [_file_findings(p, args, root) for p in paths]
    else:
        with ProcessPoolExecutor(max_workers=worker_count()) as pool:
            per_file = list(pool.map(_file_findings, paths, [args] * len(paths), [root] * len(paths)))
    counts: Counter[str] = Counter()
    failing = False
    for lines in per_file:
        for line in lines:
            top = line.split("/")[0] if "/" in line.split(":")[0] else "."
            counts[top] += 1
            if not options.report:
                print(line)
            relative = line.split(":")[0]
            if is_enforced(relative, enforced):
                failing = True
    if options.report:
        for top in sorted(counts):
            print(f"{top}: {counts[top]} unexplained bit operations")
        return 1 if failing else 0  # the gate\'s one run: the counts, and the exit by the enforced list
    return 1 if failing else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
