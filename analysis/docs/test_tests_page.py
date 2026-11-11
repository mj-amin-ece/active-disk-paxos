"""The tests page: every test file of the three binaries is on it, and every file it names exists."""

from __future__ import annotations

import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PAGE = ROOT / "docs" / "internal" / "reference" / "tests.md"
NAMED = re.compile(r"`((?:tests/(?:unit|privileged)|examples/protocols/tests)/[\w/]+\.cpp)`")


def listed_test_files() -> list[str]:
    roots = (ROOT / "tests" / "unit", ROOT / "tests" / "privileged", ROOT / "examples" / "protocols" / "tests")
    return sorted(str(path.relative_to(ROOT)) for root in roots for path in root.rglob("*_test.cpp"))


def test_every_test_file_is_on_the_tests_page():
    assert PAGE.is_file(), "docs/internal/reference/tests.md does not exist"
    text = PAGE.read_text()
    missing = [name for name in listed_test_files() if f"`{name}`" not in text]
    assert missing == [], f"test files the page does not name: {missing}"


def test_every_test_file_the_page_names_exists():
    assert PAGE.is_file(), "docs/internal/reference/tests.md does not exist"
    named: list[str] = NAMED.findall(PAGE.read_text())
    stale = [name for name in named if not (ROOT / name).is_file()]
    assert stale == [], f"files the page names that do not exist: {stale}"
