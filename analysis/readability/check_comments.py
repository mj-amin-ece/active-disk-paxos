#!/usr/bin/env python3
"""The comment check: every checked file has a head comment, and every reachable callable has a doc block.

Usage: check_comments.py [--all] [--report] [--root DIR] [DIR-or-FILE ...]

- no argument: the entries in `ENABLED` (`enabled.py`). They cover `include/<dir>` and `src/<dir>` recursively, the
  facade, the programs, the protocol cores, the clean programs and the example backends: the same files as `--all`.
- DIR: an entry (`utils`, `xdp`, `examples`, ...), checked whether enabled or not.
- FILE: a file under `include/`, `src/` or `examples/`, checked when its entry is enabled. The commit hook calls the
  check this way with every staged file, so a file added to an enabled directory is caught. A test is not checked.
- `--all`: every file of `include/` and `src/`, the programs, the protocol cores, the clean programs and the example
  backends.
- `--report`: one line per entry with its counts by kind (head-comment, doc-block); exit 0.
- `--root DIR`: the repository root (the tests use a copy).

Prints one line per finding, `path:line: head-comment: ...` or `path:line: doc-block: <qualified name>`. Exits 1 when
there is any, 0 otherwise. Runs under the system interpreter with the distribution's clang binding (`clang.cindex`),
the way clang-tidy is a system tool.

The head comment is the first comment of the file after `#pragma once`, the includes and the guards. It is a `/* */`
block or a run of `//` lines, spanning at least two source lines and followed by a blank line. A `/** */` doc block is
not one: clang attaches it to the declaration that follows, blank line or not. A file whose first comment is a `/**`
block therefore has no head.

A reachable callable of a header is one of:

- a public or protected member (method, constructor, conversion, function template) of a class a reader can name
  (not one nested under `private:`);
- a friend function defined in the class (a free function reached by argument-dependent lookup);
- a free function outside a `detail` or anonymous namespace.

These are not reachable callables:

- a destructor;
- a member `= default` or `= delete`;
- an `override` of a documented virtual (the base's block is its block; an override of an undocumented one
  inherits nothing);
- a trivial accessor (a one-line body that returns a bare member).

In a source file, the reachable callables are the function definitions longer than ten lines. The doc block is the
declaration's own comment, starting with `/**` or `///`.
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
# The entries whose files are checked are listed in enabled.py.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from clang_binding import ci, doc_comment, specialized_template  # noqa: E402
from enabled import ENABLED, entry_of  # noqa: E402
from enabled import files_of as enabled_files  # noqa: E402

MIN_HEAD_LINES = 2
LONG_FUNCTION_LINES = 10
CALLABLES = frozenset(
    {
        ci.CursorKind.FUNCTION_DECL,
        ci.CursorKind.CXX_METHOD,
        ci.CursorKind.CONSTRUCTOR,
        ci.CursorKind.FUNCTION_TEMPLATE,
        ci.CursorKind.CONVERSION_FUNCTION,
    }
)
CLASSES = frozenset(
    {
        ci.CursorKind.CLASS_DECL,
        ci.CursorKind.STRUCT_DECL,
        ci.CursorKind.CLASS_TEMPLATE,
        ci.CursorKind.UNION_DECL,
        ci.CursorKind.CLASS_TEMPLATE_PARTIAL_SPECIALIZATION,
    }
)
PREPROCESSOR = re.compile(r"^\s*#")
PRIVATE_NAMESPACES = ("", "detail")
HEAD_RULE = "a /* … */ block or // lines, two lines or more, before the first declaration: what the file is for and where it sits"


def parse_args() -> list[str]:
    """The arguments every C++ parse uses: C++23, the repository's headers, clang's own resource headers."""
    resource = subprocess.run(
        ["clang", "-print-resource-dir"], capture_output=True, text=True, check=True
    ).stdout.strip()
    args = ["-std=c++23", "-xc++", f"-I{ROOT / 'include'}", f"-I{resource}/include"]
    # The headers a test or a program includes by their bare name: the tests' support, the protocol cores, the clean
    # programs, the example backends.
    args += [
        f"-I{ROOT / part}" for part in ("tests/support", "examples/protocols", "examples/clean", "examples/backends")
    ]
    # A test's expectations are gtest's macros. Where a build fetched gtest, its headers go on the path: a machine
    # without gtest installed would otherwise parse an expectation as a call of an unknown function.
    fetched = ROOT / "build" / "debug" / "_deps" / "googletest-src"
    return args + [
        f"-isystem{fetched / part / 'include'}"
        for part in ("googletest", "googlemock")
        if (fetched / part / "include").is_dir()
    ]


def parse_args_for(path: Path, cpp_args: list[str] | None = None) -> list[str]:
    """The arguments a file's parse uses: a `.c` source (the embedded BPF programs) is parsed as C11 with the same
    include paths, every other file as C++."""
    args = cpp_args if cpp_args is not None else parse_args()
    if path.suffix == ".c":
        return ["-std=gnu11", "-xc"] + [a for a in args if a.startswith("-I")]
    return args


def rel(path: Path, root: Path = ROOT) -> str:
    try:
        return str(path.resolve().relative_to(root.resolve()))
    except ValueError:
        return str(path)


def head_comment(path: Path, root: Path = ROOT) -> str | None:
    """The finding about the file's head comment, or None when it has one."""
    lines = path.read_text().splitlines()
    first = 0
    while first < len(lines) and (not lines[first].strip() or PREPROCESSOR.match(lines[first])):
        first += 1
    if first >= len(lines):
        return None  # nothing to explain
    text = lines[first].lstrip()
    if text.startswith("/**"):  # a doc block: clang's, for the declaration under it
        return f"{rel(path, root)}:1: head-comment: missing (the first comment is a /** doc block of the declaration under it; {HEAD_RULE})"
    if text.startswith("/*"):
        last = first
        while last < len(lines) and "*/" not in lines[last]:
            last += 1
        span, after = last - first + 1, last + 1
    elif text.startswith("//"):
        last = first
        while last < len(lines) and lines[last].lstrip().startswith("//"):
            last += 1
        span, after = last - first, last
    else:
        return f"{rel(path, root)}:1: head-comment: missing ({HEAD_RULE})"
    if span < MIN_HEAD_LINES:
        return f"{rel(path, root)}:{first + 1}: head-comment: {span} line; {HEAD_RULE}"
    if after < len(lines) and lines[after].strip():
        return f"{rel(path, root)}:{first + 1}: head-comment: missing (the first comment documents the declaration under it; {HEAD_RULE})"
    return None


def _documented(cursor: ci.Cursor) -> bool:
    comment = doc_comment(cursor)
    return bool(comment) and comment.lstrip().startswith(("/**", "///"))


def _virtual_in_bases(class_cursor: ci.Cursor, name: str, depth: int = 0) -> str | None:
    """What the ancestors say of the virtual `name`.

    - `"documented"`: the nearest declaring ancestor of a base chain documents it, or the chain cannot be resolved (a
      dependent base keeps the exemption).
    - `"undocumented"`: the nearest declaring ancestor of any chain does not document it.
    - `None`: no ancestor declares it.

    The nearest declaration decides, however far up: a middle class that redeclares nothing grants nothing.
    """
    verdict: str | None = None
    for child in class_cursor.get_children():
        if child.kind != ci.CursorKind.CXX_BASE_SPECIFIER:
            continue
        base = child.type.get_declaration()
        if base.kind == ci.CursorKind.NO_DECL_FOUND or depth > 16:
            return "documented"
        # A base that is a class template's specialisation (`BaseBuffer<uint8_t>`) has no declarations on its own
        # cursor: the primary template's are the ones to read.
        template = specialized_template(base)
        base = (template.get_definition() or template) if template is not None else (base.get_definition() or base)
        declared = [
            m
            for m in base.get_children()
            if m.kind == ci.CursorKind.CXX_METHOD and m.spelling == name and m.is_virtual_method()
        ]
        here = (
            ("documented" if any(_documented(m) for m in declared) else "undocumented")
            if declared
            else _virtual_in_bases(base, name, depth + 1)
        )
        if here == "undocumented":
            return "undocumented"
        if here == "documented":
            verdict = "documented"
    return verdict


def _override(cursor: ci.Cursor) -> bool:
    """An override inherits a documented virtual's contract: the base's block is its block. An override of an
    undocumented virtual inherits nothing and needs a block of its own."""
    if not any(t.spelling == "override" for t in cursor.get_tokens()):
        return False
    return _virtual_in_bases(cursor.semantic_parent, cursor.spelling) == "documented"


def _defaulted_or_deleted(cursor: ci.Cursor) -> bool:
    """`= default` or `= delete` ends the declaration (the cursor's tokens stop before the semicolon)."""
    tokens = [t.spelling for t in cursor.get_tokens() if t.spelling != ";"]
    return len(tokens) >= 2 and tokens[-2] == "=" and tokens[-1] in ("default", "delete")


def _unwrap(node: ci.Cursor) -> ci.Cursor:
    """The expression under the implicit casts clang wraps a returned member in."""
    while node.kind == ci.CursorKind.UNEXPOSED_EXPR:
        children = list(node.get_children())
        if len(children) != 1:
            break
        node = children[0]
    return node


def is_trivial_accessor(cursor: ci.Cursor) -> bool:
    """A method whose body is one `return` of a bare member (no call, operator or literal in it)."""
    body = next((c for c in cursor.get_children() if c.kind == ci.CursorKind.COMPOUND_STMT), None)
    if body is None:
        return False
    statements = list(body.get_children())
    if len(statements) != 1 or statements[0].kind != ci.CursorKind.RETURN_STMT:
        return False
    returned = list(statements[0].get_children())
    if len(returned) != 1:
        return False
    node = _unwrap(returned[0])
    while node.kind == ci.CursorKind.MEMBER_REF_EXPR:  # a member, or a member of a member
        children = [c for c in node.get_children() if c.kind != ci.CursorKind.CXX_THIS_EXPR]
        if not children:
            return True
        if len(children) != 1:
            return False
        node = _unwrap(children[0])
    return node.kind == ci.CursorKind.DECL_REF_EXPR and not list(node.get_children())


def _lines(cursor: ci.Cursor) -> int:
    return cursor.extent.end.line - cursor.extent.start.line + 1


def _gtest_body(cursor: ci.Cursor) -> bool:
    """A `TestBody` of a class named `<Suite>_<Name>_Test`: what gtest's TEST and TEST_F macros expand to."""
    parent = cursor.semantic_parent
    return cursor.spelling == "TestBody" and parent is not None and parent.spelling.endswith("_Test")


def undocumented(path: Path, args: list[str]) -> list[tuple[int, str]]:
    """The reachable callables of `path` without a doc block, as (line, qualified name) in file order."""
    target = path.resolve()
    in_source = path.suffix in (".cpp", ".c")
    tu = ci.Index.create().parse(str(target), args=parse_args_for(path, args))
    root_cursor = tu.cursor
    assert root_cursor is not None
    found: list[tuple[int, str]] = []

    def in_file(cursor: ci.Cursor) -> bool:
        return cursor.location.file is not None and Path(cursor.location.file.name).resolve() == target

    def visit(parent: ci.Cursor, classes: list[str], private: bool) -> None:
        for cursor in parent.get_children():
            if not in_file(cursor):
                continue
            kind = cursor.kind
            if kind == ci.CursorKind.NAMESPACE:
                visit(cursor, classes, private or cursor.spelling in PRIVATE_NAMESPACES)
            elif kind in CLASSES:
                # A class nested under `private:` is no reader's to name: its public members are not reachable.
                nested_private = private or (bool(classes) and cursor.access_specifier == ci.AccessSpecifier.PRIVATE)
                visit(cursor, [*classes, cursor.spelling], nested_private)
            elif kind == ci.CursorKind.FRIEND_DECL:
                # A friend function DEFINED in the class is a free function reached by argument-dependent lookup; a
                # friend declaration names a function or a class declared (and documented) elsewhere.
                for friend in cursor.get_children():
                    if friend.kind in CALLABLES and friend.is_definition():
                        reachable = (_lines(friend) > LONG_FUNCTION_LINES) if in_source else not private
                        if reachable and not _documented(friend):
                            found.append((friend.location.line, friend.spelling))
            elif kind in CALLABLES:
                if _gtest_body(cursor):
                    continue  # TEST(Suite, Name)'s body: the test's name is its documentation
                if in_source:
                    reachable = cursor.is_definition() and _lines(cursor) > LONG_FUNCTION_LINES
                else:
                    access = cursor.access_specifier
                    reachable = (
                        not private
                        and access
                        in (ci.AccessSpecifier.PUBLIC, ci.AccessSpecifier.PROTECTED, ci.AccessSpecifier.INVALID)
                        and not _defaulted_or_deleted(cursor)
                        and not _override(cursor)
                        and not is_trivial_accessor(cursor)
                    )
                if reachable and not _documented(cursor):
                    found.append((cursor.location.line, "::".join([*classes, cursor.spelling])))

    visit(root_cursor, [], False)
    return found


def files_of(root: Path, directories: list[str], everything: bool) -> list[Path]:
    """The files to check: the headers and sources of the entries (`enabled.files_of`), or of the whole scope with
    `everything`."""
    if everything:
        return sorted(
            list((root / "include").rglob("*.h"))
            + list((root / "src").rglob("*.cpp"))
            + list((root / "src").rglob("*.c"))
            + list((root / "examples").glob("*.cpp"))
            + list((root / "examples" / "protocols").glob("*.h"))
            + list((root / "examples" / "clean").glob("*.h"))
            + list((root / "examples" / "clean").glob("c_*.cpp"))
            + list((root / "examples" / "backends").rglob("*.h"))
            + list((root / "examples" / "backends").rglob("*.cpp"))
        )
    return enabled_files(root, directories)


def _without_trailer(code: str) -> str:
    """The line without its trailing `//` comment. A `//` inside a string literal is not a comment."""
    in_string = False
    for position, character in enumerate(code):
        if character == '"' and (position == 0 or code[position - 1] != "\\"):
            in_string = not in_string
        elif character == "/" and not in_string and code.startswith("//", position):
            return code[:position].rstrip()
    return code


def glued_doc_blocks(path: Path) -> list[int]:
    """The lines where a `/**` block starts directly under the end of a declaration.

    The formatter puts a blank line between definitions and leaves a stack of declarations as it is. A documented
    declaration glued to the one above reads as part of it, so the blank line is asked for here. The line above ends
    the declaration at the block's own indentation, or deeper when the formatter wrapped the declaration and its last
    line is a continuation line. A trailing comment after the declaration does not change that.
    """
    lines = path.read_text().split("\n")
    found: list[int] = []
    for index in range(1, len(lines)):
        line, above = lines[index], lines[index - 1]
        text, above_text = line.lstrip(), above.strip()
        if not text.startswith("/**") or not above_text:
            continue
        same_or_deeper = len(above) - len(above.lstrip()) >= len(line) - len(text)
        is_comment = above_text.startswith(("//", "/*", "*")) or above_text.endswith("*/")
        ends_declaration = _without_trailer(above_text).endswith((";", "}"))
        if same_or_deeper and ends_declaration and not is_comment:
            found.append(index + 1)
    return found


def _findings_of(path: Path, args: list[str], root: Path) -> list[str]:
    """One file's findings, its head comment first."""
    findings: list[str] = []
    head = head_comment(path, root)
    if head:
        findings.append(head)
    findings += [f"{rel(path, root)}:{line}: doc-block: {name}" for line, name in undocumented(path, args)]
    findings += [
        f"{rel(path, root)}:{line}: spacing: a doc block directly under a declaration (a blank line before it)"
        for line in glued_doc_blocks(path)
    ]
    return findings


def check(paths: list[Path], args: list[str], root: Path = ROOT) -> list[str]:
    """Every finding of the files, in file order: a parse costs about a second, so the files are parsed in parallel."""
    if len(paths) <= 1:
        return [line for path in paths for line in _findings_of(path, args, root)]
    with ProcessPoolExecutor() as pool:
        per_file = pool.map(_findings_of, paths, [args] * len(paths), [root] * len(paths))
        return [line for lines in per_file for line in lines]


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="the comment check: a head comment on every file, a doc block on every reachable callable"
    )
    _ = parser.add_argument("--all", action="store_true", help="every file of include/, src/ and examples/")
    _ = parser.add_argument(
        "--report", action="store_true", help="counts per entry (head-comment, doc-block) over the targets; exit 0"
    )
    _ = parser.add_argument("--root", type=Path, default=ROOT, help="the repository root (the tests use a copy)")
    _ = parser.add_argument("targets", nargs="*", help="directories (utils, xdp, ...) or files")
    options = parser.parse_args(argv)
    root = Path(options.root)
    args = parse_args()
    if root != ROOT:
        args = [a if not a.startswith(f"-I{ROOT / 'include'}") else f"-I{root / 'include'}" for a in args]
    directories = [t for t in options.targets if not t.endswith((".h", ".cpp", ".c"))]
    files = [Path(t) for t in options.targets if t.endswith((".h", ".cpp", ".c"))]
    if options.report:
        from collections import Counter

        for entry in directories or ENABLED:
            counts = Counter(
                line.split(": ")[1].rstrip(":") for line in check(files_of(root, [entry], False), args, root)
            )
            detail = ", ".join(f"{k} {n}" for k, n in sorted(counts.items()))
            print(f"{entry}: {sum(counts.values())} findings ({detail})")
        return 0
    if options.all:
        paths = files_of(root, [], True)
    elif directories or files:
        enabled = set(ENABLED)
        in_enabled = [f for f in files if f.exists() and entry_of(f) in enabled]
        paths = files_of(root, directories, False) + in_enabled
    else:
        paths = files_of(root, ENABLED, False)
    findings = check(paths, args, root)
    for line in findings:
        print(line)
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
