"""The scope of the hygiene checks and the comment readers they share.

`SCOPE` lists what the checks read when given no path. `PROSE_ENFORCED` and `BIT_OPS_ENFORCED` name the entries whose
findings fail a run. Both cover the whole of what their check reads; the lists stay so that the tests can narrow them.
`comments_of(path)` returns the comments of a file as pieces with their line numbers, read per language; code
and string literals are never read. `sentences_of(text)` splits prose into sentences: a code span is one word, and a
doc tag (`\\param`, `\\return`, `\\see`, `\\brief`, the throws tag) starts a sentence of its own.
"""

from __future__ import annotations

import ast
import fnmatch
import itertools
import json
import os
import re
import subprocess
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

SCOPE: list[str] = [
    "include",
    "src",
    "examples",
    "tests",
    "analysis",
    "cloudlab/tools",
    "cloudlab/tests",
    "cloudlab/profile.py",
    "tools",
    "ansible",
    "justfile",
    "CMakeLists.txt",
    "cmake",
    ".github/workflows/check.yml",
    "mkdocs.yml",
    "cloudlab/README.md",
    "cloudlab/pyproject.toml",
    "cloudlab/presets",
    ".pre-commit-config.yaml",
    ".clang-tidy",
    ".clang-format",
    ".cmake-format.yaml",
    ".editorconfig",
    "ruff.toml",
    "Doxyfile",
    "build_debug.sh",
    "build_release.sh",
    "docs/internal",
    "README.md",
    "AGENTS.md",
]
# What the scope skips: the paper's frozen programs, the fixtures of the checks (they
# hold the tells by design), the research artefacts, the build trees.
EXCLUDED = (
    "analysis/loc/programs/",
    "analysis/loc/loc.txt",  # the count as the tool printed it at the tag: output, not prose
    "analysis/readability/fixtures/",
    "tests/unit/xdp/golden/",  # the generated C the golden test pins, byte for byte
    "algos/",
    "build/",
    "external/",
    ".matrix/",
    ".superpowers/",
    "__pycache__/",
    ".venv/",
)
# Every entry of the scope is enforced: a prose finding anywhere fails the run.
PROSE_ENFORCED: list[str] = list(SCOPE)
BIT_OPS_ENFORCED: list[str] = ["include", "src", "examples", "tests"]

SUFFIXES = {
    ".h": "c",
    ".cpp": "c",
    ".c": "c",
    ".py": "python",
    ".yaml": "hash",
    ".yml": "hash",
    ".sh": "hash",
    ".cmake": "hash",
    ".txt": "hash",
    ".toml": "hash",
    ".md": "markdown",
}
HASH_NAMES = {"justfile", "CMakeLists.txt", "Dockerfile", "Doxyfile", ".clang-tidy", ".clang-format", ".editorconfig"}


@dataclass
class Piece:
    line: int
    text: str


@dataclass
class Comment:
    """One comment: its pieces (one per source line) and its kind.

    The kinds: `doc` (a `/** */`, `///<` or docstring), `line` (`//` or `#`), `block` (`/* */`), `markdown` (a
    paragraph, a table cell or an admonition's line).
    """

    kind: str
    pieces: list[Piece]

    @property
    def line(self) -> int:
        return self.pieces[0].line

    @property
    def text(self) -> str:
        return " ".join(p.text for p in self.pieces).strip()


# The string fields of a preset that are prose: what the cluster is, what it is for, what a campaign served.
PRESET_PROSE_FIELDS = ("description", "use_for", "served")


def language_of(path: Path) -> str | None:
    if path.name in HASH_NAMES:
        return "hash"
    if path.suffix == ".json":
        return "preset" if "presets" in path.parts else None
    return SUFFIXES.get(path.suffix)


def enforced_dirs(default: list[str], variable: str) -> list[str]:
    """The enforced directories: the module's list, or the environment's (`variable`, a comma-separated list) for the
    tests."""
    override = os.environ.get(variable)
    return [d for d in override.split(",") if d] if override is not None else list(default)


def is_enforced(relative: str, enforced: list[str]) -> bool:
    """Whether the repository-relative path is under an enforced entry.

    An entry is a file, a directory (its whole subtree), or a pattern whose `*` stays within one path component
    (`examples/*.cpp` names the programs, not their tests).
    """
    parts = relative.split("/")
    for entry in enforced:
        entry_parts = entry.rstrip("/").split("/")
        if "*" in entry:
            if len(parts) == len(entry_parts) and all(
                fnmatch.fnmatchcase(p, e) for p, e in zip(parts, entry_parts, strict=True)
            ):
                return True
        elif parts[: len(entry_parts)] == entry_parts:
            return True
    return False


def is_excluded(path: Path, root: Path = ROOT) -> bool:
    try:
        relative = str(path.resolve().relative_to(root.resolve()))
    except ValueError:
        relative = str(path)
    return any(relative.startswith(prefix) or f"/{prefix}" in f"/{relative}" for prefix in EXCLUDED)


def git_ignored(paths: list[Path], root: Path = ROOT) -> set[Path]:
    """The paths git ignores under `root`: generated files, not text under maintenance. Empty when git cannot say.

    The names travel NUL-separated both ways, so git never quotes one (a space, a tab, a letter outside ASCII).
    """
    if not paths:
        return set()
    resolved = {str(p.resolve()): p for p in paths}
    try:
        run = subprocess.run(
            ["git", "-C", str(root), "check-ignore", "-z", "--stdin"],
            input="\0".join(resolved).encode(),
            capture_output=True,
            check=False,
        )
    except OSError:
        return set()
    return {resolved[name] for name in run.stdout.decode().split("\0") if name in resolved}


def files_of(targets: list[Path], root: Path = ROOT) -> list[Path]:
    """The files the checks read: every file of a known language under the targets (or `SCOPE`).

    `EXCLUDED` and the files git ignores are skipped below a target, but never a target itself: a caller who names an
    excluded directory or an ignored file means it.
    """
    out: list[Path] = []
    for target in targets or [root / t for t in SCOPE]:
        if target.is_dir():
            found = sorted(
                p
                for p in target.rglob("*")
                if p.is_file() and language_of(p) and not (is_excluded(p, root) and not is_excluded(target, root))
            )
            ignored = git_ignored(found, root)
            out += [p for p in found if p not in ignored]
        elif target.is_file() and language_of(target):
            out.append(target)
    return out


def _line_of(text: str, offset: int) -> int:
    return text.count("\n", 0, offset) + 1


_C_STRING = re.compile(r'R"([^(]*)\((?:.|\n)*?\)\1"|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'')
_C_BLOCK = re.compile(r"/\*(?:.|\n)*?\*/")
_C_LINE = re.compile(r"//[^\n]*")


def _blank_strings(source: str, pattern: re.Pattern[str]) -> str:
    """The source with every string literal replaced by spaces of the same length (the offsets and lines stay)."""
    return pattern.sub(lambda m: re.sub(r"[^\n]", " ", m.group(0)), source)


def _pieces(block: str, start_line: int, strip: re.Pattern[str]) -> list[Piece]:
    pieces = []
    for i, raw in enumerate(block.split("\n")):
        text = strip.sub("", raw, count=1).strip()
        if text:
            pieces.append(Piece(start_line + i, text))
    return pieces


_C_BLOCK_STRIP = re.compile(r"^\s*(/\*\*<?|/\*|\*/|\*)\s?")
# A doc block's code example (`\code` to `\endcode`) is code, not prose.
_DOC_CODE = re.compile(r"\\code\b.*?\\endcode", re.S)


def _c_comments(source: str) -> list[Comment]:
    blanked = _blank_strings(source, _C_STRING)
    comments: list[Comment] = []
    covered: list[tuple[int, int]] = []
    for m in _C_BLOCK.finditer(blanked):
        kind = "doc" if m.group(0).startswith("/**") else "block"
        text = source[m.start() : m.end()].replace("*/", "")
        text = _DOC_CODE.sub(lambda c: re.sub(r"[^\n]", " ", c.group(0)), text)  # the lines stay, the code goes
        pieces = _pieces(text, _line_of(source, m.start()), _C_BLOCK_STRIP)
        if pieces:
            comments.append(Comment(kind, pieces))
        covered.append((m.start(), m.end()))
    run: list[Piece] = []
    run_kind = "line"
    last_line = -2
    for m in _C_LINE.finditer(blanked):
        if any(a <= m.start() < b for a, b in covered):
            continue
        line = _line_of(source, m.start())
        raw = source[m.start() : m.end()]
        kind = "doc" if raw.startswith("///") else "line"
        text = re.sub(r"^///?<?\s?", "", raw).strip()
        trailing = _has_code_before(blanked, m.start())
        if trailing or line != last_line + 1 or kind != run_kind:
            if run:
                comments.append(Comment(run_kind, run))
            run, run_kind = [], kind
        if text:
            run.append(Piece(line, text))
        if trailing:  # a comment after code on its line stands alone, whatever follows
            comments.append(Comment(kind, run))
            run = []
            last_line = -2
        else:
            last_line = line
    if run:
        comments.append(Comment(run_kind, run))
    return comments


def _has_code_before(blanked: str, offset: int) -> bool:
    """Whether the line holding `offset` has code before it (a trailing comment)."""
    start = blanked.rfind("\n", 0, offset) + 1
    return bool(blanked[start:offset].strip())


def triple_slash_runs(source: str) -> list[int]:
    """The first lines of the runs of three or more `///` lines that are not `///<` trailers (one comment style)."""
    lines = source.split("\n")
    starts = []
    i = 0
    while i < len(lines):
        if re.match(r"^\s*///(?!<)", lines[i]):
            j = i
            while j < len(lines) and re.match(r"^\s*///(?!<)", lines[j]):
                j += 1
            if j - i >= 3:
                starts.append(i + 1)
            i = j
        else:
            i += 1
    return starts


_PY_TRIPLE = re.compile(r'("""|\'\'\')(?:.|\n)*?\1')
_PY_STRING = re.compile(r'[rbuf]*"(?:\\.|[^"\\\n])*"|[rbuf]*\'(?:\\.|[^\'\\\n])*\'')


def _python_comments(source: str) -> list[Comment]:
    """The docstrings (the first statement of a module, a class or a function, through `ast`: a triple-quoted data
    literal is not prose) and the `#` comments."""
    comments: list[Comment] = []
    try:
        tree = ast.parse(source)
    except SyntaxError:
        tree = None
    if tree is not None:
        for node in ast.walk(tree):
            if isinstance(node, ast.Module | ast.ClassDef | ast.FunctionDef | ast.AsyncFunctionDef) and node.body:
                first = node.body[0]
                if (
                    isinstance(first, ast.Expr)
                    and isinstance(first.value, ast.Constant)
                    and isinstance(first.value.value, str)
                ):
                    pieces = _pieces(first.value.value, first.lineno, re.compile(r"^\s*"))
                    if pieces:
                        comments.append(Comment("doc", pieces))
    blanked = _PY_TRIPLE.sub(lambda m: re.sub(r"[^\n]", " ", m.group(0)), source)
    blanked = _blank_strings(blanked, _PY_STRING)
    comments += _hash_runs(source, blanked)
    return comments


_HASH_LINE = re.compile(r"#[^\n]*")
_HASH_STRING = re.compile(r'"(?:\\.|[^"\\\n])*"|\'[^\'\n]*\'')


def _hash_runs(source: str, blanked: str) -> list[Comment]:
    comments: list[Comment] = []
    run: list[Piece] = []
    last_line = -2
    for m in _HASH_LINE.finditer(blanked):
        raw = source[m.start() : m.end()]
        if raw.startswith("#!"):
            continue
        line = _line_of(source, m.start())
        text = raw.lstrip("#").strip()
        trailing = _has_code_before(blanked, m.start())
        if trailing or line != last_line + 1:
            if run:
                comments.append(Comment("line", run))
            run = []
        if text:
            run.append(Piece(line, text))
        if trailing:
            comments.append(Comment("line", run))
            run = []
            last_line = -2
        else:
            last_line = line
    if run:
        comments.append(Comment("line", run))
    return comments


def _hash_comments(source: str) -> list[Comment]:
    return _hash_runs(source, _blank_strings(source, _HASH_STRING))


# The opener's indent is spaces or tabs on its own line: `\s*` would swallow the blank line above and pair the fences wrongly.
_FENCE = re.compile(r"^([ \t]*)(```|~~~)[^\n]*\n(?:.|\n)*?\n\1\2[^\n]*$", re.M)
_INLINE_CODE = re.compile(r"`[^`\n]*`")


_LIST_ITEM = re.compile(r"^(?:[-*+]|\d+[.)])\s+")
# A link `[text](url)` or an image is read as its text: the URL is not prose (and its parentheses are not the text's).
_LINK = re.compile(r"!?\[([^\]]*)\]\([^)\s]*(?:\s+\"[^\"]*\")?\)")


def _markdown_comments(source: str) -> list[Comment]:
    """The prose of a page: everything outside fenced code and outside the headings.

    A code span is one word (the rules tokenize it). Consecutive lines are one paragraph, and a list item is its own
    paragraph (its indented continuation lines join it). A table cell is its own comment. The header of an admonition
    is skipped and its body read.
    """
    blanked = _FENCE.sub(lambda m: re.sub(r"[^\n]", " ", m.group(0)), source)
    comments: list[Comment] = []
    run: list[Piece] = []

    def flush() -> None:
        nonlocal run
        if run:
            comments.append(Comment("markdown", run))
        run = []

    for i, raw in enumerate(blanked.split("\n"), start=1):
        text = _LINK.sub(r"\1", raw).strip()
        if text.startswith("|") and set(text) <= set("|-: "):
            text = ""  # a table's rule row
        if not text or text.startswith(("#", "!!!", "???")):
            flush()
            continue
        if text.startswith("|"):
            flush()
            for cell in text.strip("|").split("|"):
                if cell.strip():
                    comments.append(Comment("markdown", [Piece(i, cell.strip())]))
            continue
        if _LIST_ITEM.match(text):
            flush()
            text = _LIST_ITEM.sub("", text, count=1)
        run.append(Piece(i, text))
    flush()
    return comments


_PRESET_FIELD = re.compile(r'^\s*"(?:' + "|".join(PRESET_PROSE_FIELDS) + r')"\s*:\s*("(?:[^"\\]|\\.)*")', re.M)


def _preset_comments(source: str) -> list[Comment]:
    """The prose fields of a preset (`PRESET_PROSE_FIELDS`), each a one-line string value, as markdown comments."""
    found: list[Comment] = []
    for match in _PRESET_FIELD.finditer(source):
        text = json.loads(match.group(1))
        found.append(Comment("markdown", [Piece(_line_of(source, match.start(1)), text)]))
    return found


def comments_of(path: Path) -> list[Comment]:
    """Every comment of the file, by its language; an unknown language has none."""
    language = language_of(path)
    source = path.read_text(errors="replace")
    if language == "c":
        return _c_comments(source)
    if language == "python":
        return _python_comments(source)
    if language == "hash":
        return _hash_comments(source)
    if language == "markdown":
        return _markdown_comments(source)
    if language == "preset":
        return _preset_comments(source)
    return []


_TAG = re.compile(r"(?<!\S)(?=\\(?:param|return|throws?|see|brief|tparam|note)\b)")
# A sentence ends at `.`, `!` or `?` before a capital, a code span, a tag or a quote; a list item (`- `) starts one.
_SPLIT = re.compile(r"(?<=[.!?])\s+(?=[A-Z`\\(\"'])|\s+(?=- [A-Za-z0-9`])")


def tokenized(text: str) -> str:
    """The text with every code span replaced by a same-length placeholder word: the offsets stay, a span is one word.
    The word starts with a capital, so a sentence may start with a code span."""
    return _INLINE_CODE.sub(lambda m: "C" + "c" * (len(m.group(0)) - 1), text)


def sentence_spans(text: str) -> list[tuple[int, int]]:
    """The (start, end) offsets of the sentences of `text`, split on its tokenized copy.

    A code span is one word, a doc tag starts a sentence, a period inside a word (`engine.cpp`, `1.5`) ends none.
    """
    tokens = tokenized(text)
    cuts = {0, len(text)}
    for pattern in (_TAG, _SPLIT):
        for m in pattern.finditer(tokens):
            cuts.add(m.end())
    edges = sorted(cuts)
    spans = []
    for a, b in itertools.pairwise(edges):
        if text[a:b].strip():
            spans.append((a, b))
    return spans


def sentences_of(text: str) -> list[str]:
    """The sentences of a comment's text, as written (code spans kept)."""
    return [text[a:b].strip() for a, b in sentence_spans(text)]


def sentence_lines(comment: Comment) -> list[tuple[int, str, str]]:
    """The sentences of a comment: the line each starts on, the sentence as written, and its tokenized form.

    The tokenized form (a code span one word) is for the rules that must not read code.
    """
    joined = ""
    starts: list[tuple[int, int]] = []
    for piece in comment.pieces:
        starts.append((len(joined), piece.line))
        joined += piece.text + " "
    tokens = tokenized(joined)
    out: list[tuple[int, str, str]] = []
    for a, b in sentence_spans(joined):
        first = a + len(joined[a:b]) - len(joined[a:b].lstrip())
        line = max((ln for off, ln in starts if off <= first), default=comment.line)
        out.append((line, joined[a:b].strip(), tokens[a:b].strip()))
    return out
