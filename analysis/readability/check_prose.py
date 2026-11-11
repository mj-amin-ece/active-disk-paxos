#!/usr/bin/env python3
"""The prose check: the mechanical tells of machine-written prose, refused in comments, doc blocks and pages.

It reads the comments and doc blocks of the code, the plays and the tooling, and the prose of the pages. What a check
cannot judge (whether a sentence is true or plain) is the reviewer's.

Usage: check_prose.py [--report] [--root DIR] [PATH ...]

- no path: every file of the scope (`hygiene_scope.SCOPE`).
- PATH: a file or a directory.
- `--report`: one line per top-level directory with its counts by rule; exit 0.
- `--root DIR`: the repository root (the tests use a copy).

Prints one `path:line: prose: <rule>: <excerpt>` per finding. Exits 1 when a finding is in an enforced entry
(`hygiene_scope.PROSE_ENFORCED`, or `HYGIENE_PROSE_ENFORCED` in the environment), 0 otherwise.

The rules, each read over one sentence except `triple-slash`, which reads the lines of the file:

- dash: `—`, `–`, or ` -- ` used as punctuation (`--flag` and a code span are not).
- history: a reference to the record of the overhaul. That is a numbered phase, a ruling number (`R12`), `part A`,
  `parity 3`, `readability 2`, `offload readiness`, or an audit or review id (`F-10.6`, `I-2`, `X-3`, `G7`). A
  document of the record (`cleanup spec`, `hygiene design`) and a numbered milestone count too.
- length: more than 30 words (a code span counts one).
- nesting: a parenthesis inside a parenthesis.
- possessive: three or more possessives in one sentence.
- throws: a throws tag not of the form "\\throws `XError` (`code`)", or spelled `\\throw`.
- triple-slash: three or more `///` lines in a row in a C or C++ file (one comment style: `/** */` blocks, `///<`
  trailers).
- line-number: `file.ext:123` in a page of docs/internal (positions rot; the pages name files and symbols).
"""

from __future__ import annotations

import argparse
import re
import sys
from collections import Counter, defaultdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from hygiene_scope import (
    PROSE_ENFORCED,
    ROOT,
    Comment,
    comments_of,
    enforced_dirs,
    files_of,
    is_enforced,
    sentence_lines,
    triple_slash_runs,
)

MAX_WORDS = 30
MAX_POSSESSIVES = 2
DASH = re.compile(r"—|–|(?<=\S) -- (?=\S)|(?<=\S) --,")
HISTORY = re.compile(
    r"\b(phase[ -]\d+|R\d{1,3}|part [AB]|parity(?:'s)?(?: phase)? \d|readability(?:'s)?(?: phase)? \d"
    r"|offload readiness|[FX]-\d+(?:\.\d+)?|I-\d+|G\d{1,2}"
    r"|(?:cleanup|readability|hygiene|parity|audit) (?:spec|design|plan)|milestone \d+)\b"
)
POSSESSIVE = re.compile(r"\w's\b|\ws'\s")
THROWS_LINE = re.compile(r"\\throws?\b")
THROWS_FORM = re.compile(r"\\throws `[A-Za-z]+Error` \(`[a-z-]+`\)")
LINE_NUMBER = re.compile(r"\b[\w./-]+\.(?:h|cpp|c|py|yaml|yml|sh|md|toml|txt):\d+\b")


def nested(sentence: str) -> bool:
    depth = 0
    for ch in sentence:
        if ch == "(":
            depth += 1
            if depth > 1:
                return True
        elif ch == ")":
            depth = max(0, depth - 1)
    return False


def rule_findings(raw: str, tokens: str, in_pages: bool) -> list[tuple[str, str]]:
    """The rules one sentence breaks: (rule, what to show).

    The prose rules read the tokenized sentence (a code span is one word and never prose). The throws rule and the
    line-number rule read the sentence as written.
    """
    out = []
    if DASH.search(tokens):
        out.append(("dash", excerpt(raw)))
    if history := HISTORY.findall(tokens):
        out.append(("history", ", ".join(dict.fromkeys(history))))
    if len(tokens.split()) > MAX_WORDS:
        out.append(("length", f"{len(tokens.split())} words: {excerpt(raw)}"))
    if nested(tokens):
        out.append(("nesting", excerpt(raw)))
    if len(POSSESSIVE.findall(tokens)) > MAX_POSSESSIVES:
        out.append(("possessive", excerpt(raw)))
    if THROWS_LINE.search(raw) and not THROWS_FORM.search(raw):
        out.append(("throws", excerpt(raw)))
    if in_pages and LINE_NUMBER.search(raw):
        out.append(("line-number", excerpt(raw)))
    return out


def excerpt(sentence: str) -> str:
    return sentence if len(sentence) <= 60 else sentence[:57] + "..."


def findings_of(path: Path, root: Path = ROOT) -> list[tuple[int, str, str]]:
    """Every (line, rule, excerpt) of one file."""
    relative = _relative(path, root)
    in_pages = relative.startswith("docs/internal/")
    out: list[tuple[int, str, str]] = []
    comment: Comment
    for comment in comments_of(path):
        for line, raw, tokens in sentence_lines(comment):
            for rule, text in rule_findings(raw, tokens, in_pages):
                out.append((line, rule, text))
    if path.suffix in (".h", ".cpp", ".c"):
        out += [
            (line, "triple-slash", "a run of /// lines") for line in triple_slash_runs(path.read_text(errors="replace"))
        ]
    return sorted(out)


def _relative(path: Path, root: Path) -> str:
    try:
        return str(path.resolve().relative_to(root.resolve()))
    except ValueError:
        return str(path)


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="the prose check: the mechanical tells of machine-written prose in comments and pages"
    )
    parser.add_argument("--report", action="store_true", help="counts per top-level directory, exit 0")
    parser.add_argument("--root", type=Path, default=ROOT, help="the repository root (the tests use a copy)")
    parser.add_argument("targets", nargs="*", type=Path, help="files or directories; none: the whole scope")
    options = parser.parse_args(argv)
    root = options.root
    paths = files_of(options.targets, root)
    enforced = enforced_dirs(PROSE_ENFORCED, "HYGIENE_PROSE_ENFORCED")
    counts: dict[str, Counter[str]] = defaultdict(Counter)
    failing = False
    for path in paths:
        relative = _relative(path, root)
        top = relative.split("/")[0] if "/" in relative else "."
        for line, rule, text in findings_of(path, root):
            counts[top][rule] += 1
            if not options.report:
                print(f"{relative}:{line}: prose: {rule}: {text}")
            if is_enforced(relative, enforced):
                failing = True
    if options.report:
        for top in sorted(counts):
            total = sum(counts[top].values())
            detail = ", ".join(f"{rule} {n}" for rule, n in sorted(counts[top].items()))
            print(f"{top}: {total} findings ({detail})")
        return 0
    return 1 if failing else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
