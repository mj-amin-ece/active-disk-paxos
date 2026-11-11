#!/usr/bin/env python3
"""The exception map is generated: this check regenerates it and diffs it against the committed page.

Two gates, in order:

- every throw of the library is one of the three classes with a code
  (census.untyped; exit 1 listing the sites otherwise);
- the committed docs/internal/internals/exceptions.md equals what
  `census.py --generate` writes (exit 1 with the unified diff otherwise). The
  generator reads include/utils/error.h, the census of the sites and
  analysis/exceptions/conditions.md.

It runs in `just check` and as the pre-commit hook `exception-map`.

    python3 analysis/exceptions/check_map.py            # the repository's tree against its map

Tests: analysis/exceptions/test_check_map.py.
"""

from __future__ import annotations

import argparse
import difflib
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import census


def check(header: Path, roots: list[Path], conditions: str, page: str, root: Path) -> list[str]:
    """The unified diff between `page` and the map generated from `header`, `roots` and `conditions`; empty when they match."""
    generated = census.generate(header, roots, conditions, root)
    return list(difflib.unified_diff(page.splitlines(), generated.splitlines(), "committed", "generated", lineterm=""))


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", default=Path(__file__).resolve().parents[2], type=Path)
    ap.add_argument(
        "--map",
        default=None,
        type=Path,
        help="the exception map (default: docs/internal/internals/exceptions.md under --root)",
    )
    args = ap.parse_args(argv)
    root: Path = args.root
    header = root / "include" / "utils" / "error.h"
    roots = [r for r in (root / "include", root / "src") if r.exists()]
    rows = census.throws(roots, header)
    bad = census.untyped(rows)
    for r in bad:
        print(f"{census._rel(r.file, root).as_posix()}:{r.line} {r.type} {r.message or '(built at the site)'}")
    if bad:
        print(
            f"{len(bad)} untyped throw(s): every throw is a ConfigError, an EnvironmentError or a LogicError with an ErrorCode"
        )
        return 1
    conditions = (root / "analysis" / "exceptions" / "conditions.md").read_text()
    page = (args.map or root / "docs" / "internal" / "internals" / "exceptions.md").read_text()
    diff = check(header, roots, conditions, page, root)
    if diff:
        print("\n".join(diff))
        print(
            "the exception map is stale: python3 analysis/exceptions/census.py --generate > docs/internal/internals/exceptions.md"
        )
        return 1
    print(f"the exception map matches the codes and the census ({len(rows)} throw sites)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
