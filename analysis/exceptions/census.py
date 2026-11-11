#!/usr/bin/env python3
"""Every `throw` in the library, with its file, line, type, code and message; the exception map generated from them.

The census is the inventory `just check` prints and the source of the
exception map. Every throw of the library is a `ConfigError`, an
`EnvironmentError` or a `LogicError` with an `ErrorCode`; `--check` lists the
sites that are not and exits 1. The codes' names come from `to_string` in
include/utils/error.h, nothing is mirrored by hand. A comment line is never a
throw; a bare `throw;` is listed as a rethrow and is never untyped.

`--generate` writes the exception map. The map has one section per class and
in it one subsection per code. A subsection gives the WHEN and the DO of the
code's doc comment in error.h (`///< <when>. Do: <what to do>.`) and the sites
that throw it. The conditions that do not throw follow, copied verbatim from
analysis/exceptions/conditions.md, then how to handle. The check in
check_map.py regenerates and diffs.

Usage:

- `python3 analysis/exceptions/census.py`: the markdown table over include/ and src/;
- `python3 analysis/exceptions/census.py --format json`: the same as JSON;
- `python3 analysis/exceptions/census.py --check`: exit 1 on an untyped throw;
- `python3 analysis/exceptions/census.py --generate > docs/internal/internals/exceptions.md`: the map;
- `python3 analysis/exceptions/census.py path/to/dir ...`: other roots (tests).
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from dataclasses import dataclass
from pathlib import Path

THROW = re.compile(r"\bthrow\s+([A-Za-z_][\w:]*)\s*\(")
RETHROW = re.compile(r"\bthrow\s*;")
LITERAL = re.compile(r'^\s*"((?:[^"\\]|\\.)*)"')
CODE = re.compile(r"ErrorCode::(\w+)")
NAME_CASE = re.compile(r'case ErrorCode::(\w+):\s*return\s+"([a-z0-9-]+)";')
COMMENT = re.compile(r"^\s*(//|/\*|\*)")
CLASS_LINE = re.compile(r"^\s*//\s*\w+:\s*(.*?)\s*\((ConfigError|EnvironmentError|LogicError)\)\s*$")
CODE_LINE = re.compile(r"^\s*(\w+),\s*///<\s*(.*?)\s*$")
# A `///<` line with no enumerator before it continues the comment of the code above (the formatter wraps them).
CONTINUATION_LINE = re.compile(r"^\s*///<\s*(.*?)\s*$")
CLASSES = ("ConfigError", "EnvironmentError", "LogicError")
GROUP_TITLES = {
    "ConfigError": "Configuration errors",
    "EnvironmentError": "Environment errors",
    "LogicError": "Logic errors",
}
RETHROW_TYPE = "(rethrow)"
REPO = Path(__file__).resolve().parents[2]
ERROR_HEADER = REPO / "include" / "utils" / "error.h"
CONDITIONS = REPO / "analysis" / "exceptions" / "conditions.md"

PREAMBLE = """# Exception map

!!! info "Generated"
    This page is generated from the doc comments of the codes in `include/utils/error.h`
    and the census of the throw sites:
    `python3 analysis/exceptions/census.py --generate > docs/internal/internals/exceptions.md`.
    The pre-commit hook `exception-map` (`analysis/exceptions/check_map.py`) regenerates
    it and fails on a difference. Edit the comments and the sites, never this page.

!!! info "Source of truth"
    `include/utils/error.h` (the codes and their `///<` comments), every
    `throw` under `include/` and `src/` (the census), and
    `analysis/exceptions/conditions.md` (the counted conditions).

Every throw of the library carries a class and a code from
`include/utils/error.h`. The three classes are:

- `commpass::ConfigError`: the configuration of the caller cannot be honoured on this host.
- `commpass::EnvironmentError`: the operating system or a device refused something.
- `commpass::LogicError`: a method was called where the programming model forbids it, or a
  library invariant failed.

All three are a `commpass::Error`, which is a `std::runtime_error`. There is one code per kind
of cause, not per site. Each code below says **when** it is thrown and what to **do**, then
lists the files that throw it with the message each site gives.

Match on `code()` (an `ErrorCode`, printable with `to_string`), never on the message: the
message is a sentence for a human. A bare `throw;` re-raises one of these and is not listed.
The conditions the loop meets and survives do not throw. A refused send, an errored completion
and a datagram from a stranger are counted, and the last section lists the counters.
"""

HOW_TO_HANDLE = """## How to handle

The library fails fast. Every error above is a programming error, a configuration this host
cannot honour, or an environment failure the call site cannot recover from. Two strategies
work in practice:

1. Catch at the top of `main` and log:
   ```cpp
   try {
     auto instance = Commpass::init(/* … */);
     // … register the routines …
     instance.run();
   } catch (const commpass::Error &e) {
     std::cerr << "fatal: " << commpass::to_string(e.code()) << ": " << e.what() << '\\n';
     return 1;
   }
   ```
2. Let it propagate in a test or under a debugger. The message and a core dump are the
   shortest path to a fix.

Recovering inside a routine or a timer callback is rarely useful. The errors above say that
something is wrong with the host or the registration, not with the data. A peer that fails is
a state, not an error: `cluster().remote(p).reachable()` reads it. A backend that refuses a
frame returns `false` from `send` and counts it.

## Cross-references

- Lifecycle errors (init, discovery): [Lifecycle](../programming-model/lifecycle.md).
- Backend errors and the counters (`send`, `poll`): [Backend implementations](backends.md).
- Isolation errors: [CPU & isolation](isolation.md).
- Register errors (`create_register`, the one-sided plane, the batches): [Registers](../programming-model/registers.md).
- Errors of the kernel-side routines and the DSL: [Kernel-side routines](../programming-model/kernel-actions.md), [DSL](../programming-model/dsl.md).
"""


@dataclass(frozen=True)
class Code:
    name: str  # the enumerator
    klass: str  # ConfigError | EnvironmentError | LogicError
    when: str
    do: str
    kebab: str  # the name to_string gives it


@dataclass(frozen=True)
class Throw:
    file: Path
    line: int
    type: str  # the exception type as written, or "(rethrow)" for a bare `throw;`
    code: str | None  # the code's kebab-case name (the enumerator when the header does not name it)
    message: str | None  # the literal the message is or starts with, or None when it has none
    partial: bool = False  # the literal is only the start: values are appended at the site
    builder: str | None = None  # the helper whose result is the message, when a call builds it


def code_names(header: Path = ERROR_HEADER) -> dict[str, str]:
    """Enumerator -> kebab-case name, from the `case ErrorCode::X: return "x";` lines of error.h."""
    return {m.group(1): m.group(2) for m in NAME_CASE.finditer(header.read_text())}


def _after_first_argument(args: str) -> str:
    """The argument list after its first top-level comma: what follows the code, which may be an expression."""
    depth = 0
    for index, char in enumerate(args):
        if char in "([{":
            depth += 1
        elif char in ")]}":
            depth -= 1
        elif char == "," and depth == 0:
            return args[index + 1 :]
    return args


def _message_of(args: str) -> tuple[str | None, bool, str | None]:
    """What the message argument is: (the literal it is or starts with, whether values follow it, the helper that
    builds it). A format string is a whole literal; `std::string("x") + y` and `"x" + y` start with one."""
    rest = _after_first_argument(args) if CODE.search(args) else args
    formatted = re.match(r"\s*fmt::format\(\s*", rest)
    if formatted:
        literal = LITERAL.match(rest[formatted.end() :])
        return (literal.group(1) if literal else None), False, None
    wrapped = re.match(r"\s*std::string\(\s*", rest)
    literal = LITERAL.match(rest[wrapped.end() :] if wrapped else rest)
    if literal:
        after = (rest[wrapped.end() :] if wrapped else rest)[literal.end() :].lstrip(") ")
        return literal.group(1), after.startswith("+"), None
    helper = re.match(r"\s*((?:\w+::)*\w+)\s*\(", rest)
    return None, False, (helper.group(1).split("::")[-1] if helper else None)


def throws(roots: list[Path], header: Path = ERROR_HEADER) -> list[Throw]:
    names = code_names(header) if header.exists() else {}
    out: list[Throw] = []
    for root in roots:
        for path in sorted(p for p in root.rglob("*") if p.suffix in (".h", ".cpp")):
            lines = path.read_text().splitlines()
            for number, text in enumerate(lines, 1):
                if COMMENT.match(text):
                    continue
                m = THROW.search(text)
                if m:
                    # the statement may continue on the next lines (the code or the message on its own line)
                    args = text[m.end() :]
                    for following in lines[number : number + 4]:
                        if ";" in args:
                            break
                        args += " " + following.strip()
                    code = CODE.search(args)
                    message, partial, builder = _message_of(args)
                    out.append(
                        Throw(
                            path,
                            number,
                            m.group(1),
                            names.get(code.group(1), code.group(1)) if code else None,
                            message,
                            partial,
                            builder,
                        )
                    )
                elif RETHROW.search(text):
                    out.append(Throw(path, number, RETHROW_TYPE, None, None))
    return out


def untyped(rows: list[Throw]) -> list[Throw]:
    """The throws that are not one of the three classes with a code (a rethrow is never one)."""
    return [r for r in rows if r.type != RETHROW_TYPE and not (r.type.rsplit("::", 1)[-1] in CLASSES and r.code)]


def _rel(path: Path, root: Path) -> Path:
    return path.relative_to(root) if path.is_relative_to(root) else path


def markdown(rows: list[Throw], root: Path) -> str:
    lines = ["| site | type | code | message |", "|---|---|---|---|"]
    for r in rows:
        message = r.message or ("" if r.type == RETHROW_TYPE else "(built at the site)")
        lines.append(
            f"| `{_rel(r.file, root)}:{r.line}` | `{r.type}` | {('`' + r.code + '`') if r.code else ''} | {message} |"
        )
    return "\n".join(lines)


def _parse_header(header: Path) -> tuple[list[Code], dict[str, str]]:
    """The codes of the enum in order, and each class's description from its group comment."""
    names = code_names(header)
    comments: list[tuple[str, str, list[str]]] = []  # (the enumerator, its class, the lines of its comment)
    descriptions: dict[str, str] = {}
    klass: str | None = None
    inside = False
    for line in header.read_text().splitlines():
        if line.startswith("enum class ErrorCode"):
            inside = True
            continue
        if not inside:
            continue
        if line.startswith("};"):
            break
        if m := CLASS_LINE.match(line):
            klass = m.group(2)
            descriptions[klass] = m.group(1)
            continue
        if (m := CODE_LINE.match(line)) and klass is not None:
            comments.append((m.group(1), klass, [m.group(2)]))
        elif (m := CONTINUATION_LINE.match(line)) and comments:
            comments[-1][2].append(m.group(1))
    codes: list[Code] = []
    for name, code_class, lines in comments:
        when, _, do = " ".join(lines).partition(". Do: ")
        codes.append(Code(name, code_class, when.rstrip("."), do.rstrip("."), names.get(name, name)))
    return codes, descriptions


def parse_codes(header: Path = ERROR_HEADER) -> list[Code]:
    return _parse_header(header)[0]


def _code_span(text: str) -> str:
    """The text as a Markdown code span; a text that holds a backtick takes the two-backtick form."""
    if "`" not in text:
        return f"`{text}`"
    return f"`` {text} ``" if text.startswith("`") or text.endswith("`") else f"``{text}``"


def _site_rows(found: list[Throw], root: Path) -> list[str]:
    """One row per file and message of a code, in the order met: the file, then the message as the code writes it.

    A row names no line: a position rots with the next edit above it, and the message finds the site. Several throws
    with one message in one file are one row that says how many. A message built at the site shows the literal it
    starts with, or the helper that returns it.
    """
    counts: dict[tuple[str, str], int] = {}
    for r in found:
        if r.message is not None:
            shown = _code_span(r.message) + (", then values built at the site" if r.partial else "")
        elif r.builder is not None:
            shown = f"built by `{r.builder}`"
        else:
            shown = "the message is built at the site"
        key = (_rel(r.file, root), shown)
        counts[key] = counts.get(key, 0) + 1
    return [
        f"- `{file}`: {shown}{f' ({count} sites)' if count > 1 else ''}\n" for (file, shown), count in counts.items()
    ]


def generate(header: Path, roots: list[Path], conditions: str, root: Path) -> str:
    """The exception map: the preamble, one section per class, one subsection per code, the conditions, how to handle."""
    codes, descriptions = _parse_header(header)
    sites: dict[str, list[Throw]] = {c.kebab: [] for c in codes}
    for r in throws(roots, header):
        if r.code is not None and r.code in sites:
            sites[r.code].append(r)
    out = [PREAMBLE]
    for klass in CLASSES:
        out.append(f"\n## {GROUP_TITLES[klass]} (`{klass}`)\n")
        if klass in descriptions:
            out.append(f"\n{descriptions[klass][0].upper() + descriptions[klass][1:]}.\n")
        for c in (c for c in codes if c.klass == klass):
            out.append(f"\n### `{c.kebab}` {{#code-{c.kebab}}}\n\n**When:** {c.when}.\n\n**Do:** {c.do}.\n\n")
            if sites[c.kebab]:
                out.extend(_site_rows(sites[c.kebab], root))
            else:
                out.append("- No site throws it.\n")
    out.append("\n## Conditions that do not throw\n\n" + conditions.strip() + "\n\n")
    out.append(HOW_TO_HANDLE)
    return "".join(out)


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("roots", nargs="*", default=["include", "src"])
    ap.add_argument("--format", choices=["md", "json"], default="md")
    ap.add_argument("--check", action="store_true", help="list the untyped throws and exit 1 when there is one")
    ap.add_argument(
        "--generate", action="store_true", help="print the exception map (docs/internal/internals/exceptions.md)"
    )
    ap.add_argument(
        "--header", default=None, help="the error.h to read the code names from (default: the repository's)"
    )
    ap.add_argument(
        "--conditions",
        default=None,
        help="the conditions block the generated map ends with (default: analysis/exceptions/conditions.md)",
    )
    a = ap.parse_args(argv)
    roots = [Path(r) if Path(r).is_absolute() else REPO / r for r in a.roots]
    header = Path(a.header) if a.header else ERROR_HEADER
    if a.generate:
        conditions = Path(a.conditions) if a.conditions else CONDITIONS
        print(generate(header, roots, conditions.read_text(), REPO), end="")
        return 0
    rows = throws(roots, header)
    if a.check:
        bad = untyped(rows)
        for r in bad:
            print(f"{_rel(r.file, REPO)}:{r.line} {r.type} {r.message or '(built at the site)'}")
        print(f"{len(bad)} untyped throw(s) of {len(rows)}", file=sys.stderr)
        return 1 if bad else 0
    if a.format == "json":
        print(
            json.dumps(
                [
                    {
                        "file": str(_rel(r.file, REPO)),
                        "line": r.line,
                        "type": r.type,
                        "code": r.code,
                        "message": r.message,
                    }
                    for r in rows
                ],
                indent=1,
            )
        )
    else:
        print(markdown(rows, REPO))
        print(f"\n{len(rows)} throw sites", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
