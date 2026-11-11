#!/usr/bin/env python3
"""The docs-path check: every path a prose page names exists.

Pages: the MkDocs site (docs/internal/**/*.md), AGENTS.md, README.md, the
READMEs of cloudlab/, ansible/, ansible/roles/*/ and analysis/*/.

A path is one of two things:

- a backtick token with at least one slash whose first segment is a top-level
  entry of the tree: `include/commpass.h`, `tests/unit/`, `src/x.cpp:42`,
  `examples/abd`;
- the path of a GitHub link to this repository:
  https://github.com/swystems/commpass/(blob|tree)/main/<path>.

Resolution:

- a `:line` or `:line-line` suffix and a trailing slash are dropped;
- a token with a glob or brace character or a `::` is not a path;
- a token with a hidden component after the first is not a path either;
- the path is tried from the repository root, then relative to the page's own
  directory (cloudlab/README.md says `tools/matrix.py`);
- `examples/<name>` names the program built from `examples/<name>.cpp`.

A path `.gitignore` excludes is not missing. `git check-ignore` decides:
cloudlab/manifests/ and the inventories are such paths. It is absent on
purpose on a clean checkout, and the pages that say where to put it name it.

Exit 1 with one line per missing path. Tests: analysis/docs/test_check_paths.py.
"""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from dataclasses import asdict, dataclass
from pathlib import Path

TOP_LEVEL = (
    "include",
    "src",
    "tests",
    "examples",
    "analysis",
    "cloudlab",
    "ansible",
    "tools",
    "docs",
    "vm",
    "cmake",
    "algos",
    ".github",
)
PAGES = (
    "docs/internal/**/*.md",
    "AGENTS.md",
    "README.md",
    "cloudlab/README.md",
    "ansible/README.md",
    "ansible/roles/*/README.md",
    "analysis/*/README.md",
)
BACKTICK = re.compile(r"`([^`\s]+)`")
GITHUB = re.compile(r"https://github\.com/swystems/commpass/(?:blob|tree)/main/([^)\s#`]+)")
LINE_SUFFIX = re.compile(r":\d+(?:[-–]\d+)?$")
NOT_A_PATH = set("*{}…<>?")


@dataclass(frozen=True)
class Missing:
    page: str
    line: int
    path: str


def candidates(line: str) -> list[str]:
    """Every token of `line` that names a path of this tree, GitHub links first."""
    out = [m.group(1) for m in GITHUB.finditer(line)]
    for m in BACKTICK.finditer(line):
        token = m.group(1)
        if "/" in token and token.split("/", 1)[0] in TOP_LEVEL:
            out.append(token)
    return out


def normalise(token: str) -> str | None:
    """The path to test, or None for a token that is not one path (a glob, a brace list)."""
    if NOT_A_PATH & set(token) or "::" in token:
        return None  # a glob, a brace list, or a qualified name (`src/commpass.cpp::run`)
    path = LINE_SUFFIX.sub("", token).rstrip("/")
    if any(part.startswith(".") for part in path.split("/")[1:]):
        return None  # vm/.vagrant/..., cloudlab/.venv/...: generated or ignored content, present on some machines only
    return path or None


def exists(root: Path, page: Path, path: str) -> bool:
    if (root / path).exists() or (page.parent / path).exists():
        return True
    return path.startswith("examples/") and (root / (path + ".cpp")).is_file()


def ignored(root: Path, path: str) -> bool:
    """Whether `.gitignore` excludes `path`: such a path is absent on a clean checkout by design."""
    try:  # the path and the path as a directory: a directory pattern (`cloudlab/manifests/`) matches an absent path only with the slash
        return any(
            subprocess.run(
                ["git", "-C", str(root), "check-ignore", "-q", "--", form], capture_output=True, check=False
            ).returncode
            == 0
            for form in (path, path + "/")
        )
    except OSError:
        return False  # no git: nothing is ignored


def check(root: Path) -> list[Missing]:
    missing: list[Missing] = []
    pages = sorted({p for pattern in PAGES for p in root.glob(pattern) if p.is_file()})
    for page in pages:
        for lineno, line in enumerate(page.read_text().splitlines(), 1):
            for token in candidates(line):
                path = normalise(token)
                if path is not None and not exists(root, page, path) and not ignored(root, path):
                    missing.append(Missing(page.relative_to(root).as_posix(), lineno, path))
    return missing


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", default=Path(__file__).resolve().parents[2], type=Path)
    parser.add_argument("--format", choices=("text", "json"), default="text")
    args = parser.parse_args(argv)
    missing = check(args.root)
    if args.format == "json":
        print(json.dumps([asdict(m) for m in missing], indent=2))
    else:
        for m in missing:
            print(f"{m.page}:{m.line}: {m.path} does not exist")
        print(f"{len(missing)} missing path(s)")
    return 1 if missing else 0


if __name__ == "__main__":
    sys.exit(main())
