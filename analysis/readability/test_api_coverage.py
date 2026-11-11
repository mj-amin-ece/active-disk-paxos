"""The API page covers the public surface: every public member of `Commpass` and every field of its options.

The names come from the headers through libclang, the way the comment check reads them. The test lives beside that
check because only the system interpreter has the binding. A name is covered when the page writes it in a code span or
a code block. Overloads share a name, so one block covers them.
"""

from __future__ import annotations

import functools
import re
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).parent))
try:
    from clang_binding import ci  # the binding of the system interpreter, matching its libclang
except ImportError:
    pytest.skip("clang.cindex is not available in this interpreter", allow_module_level=True)

from check_comments import parse_args  # noqa: E402

PAGE = ROOT / "docs" / "internal" / "api.md"
FACADE = ROOT / "include" / "commpass.h"
OPTIONS = ROOT / "include" / "commpass" / "options.h"
# The option structs the API page gives a table to: of the instance, of the system configuration, of a register.
OPTION_HEADERS = (
    OPTIONS,
    ROOT / "include" / "system" / "configuration.h",
    ROOT / "include" / "runtime" / "registers" / "core.h",
)
OPTION_STRUCTS = frozenset({"CommpassOptions", "SystemConfiguration", "RegisterOptions"})
MEMBER_KINDS = (
    ci.CursorKind.CXX_METHOD,
    ci.CursorKind.FUNCTION_TEMPLATE,
    ci.CursorKind.TYPE_ALIAS_DECL,
    ci.CursorKind.TYPEDEF_DECL,
    ci.CursorKind.FIELD_DECL,
    ci.CursorKind.STRUCT_DECL,
    ci.CursorKind.CLASS_DECL,
    ci.CursorKind.ENUM_DECL,
)
RECORD_KINDS = (ci.CursorKind.STRUCT_DECL, ci.CursorKind.CLASS_DECL)


def _in_file(cursor: ci.Cursor, path: Path) -> bool:
    return cursor.location.file is not None and Path(cursor.location.file.name).resolve() == path.resolve()


def _walk(cursor: ci.Cursor, path: Path):
    for child in cursor.get_children():
        if child.kind == ci.CursorKind.NAMESPACE:
            yield from _walk(child, path)
        elif _in_file(child, path):
            yield child


@functools.cache
def public_members() -> frozenset[str]:
    """The names of the public methods, aliases and nested types of `commpass::Commpass` (no operator, no special
    member)."""
    unit = ci.Index.create().parse(str(FACADE), args=parse_args())
    names: set[str] = set()
    for cursor in _walk(unit.cursor, FACADE):
        if cursor.kind != ci.CursorKind.CLASS_DECL or cursor.spelling != "Commpass" or not cursor.is_definition():
            continue
        for member in cursor.get_children():
            if member.access_specifier != ci.AccessSpecifier.PUBLIC or member.kind not in MEMBER_KINDS:
                continue
            if member.spelling and not member.spelling.startswith("operator"):
                names.add(member.spelling)
    return frozenset(names)


@functools.cache
def option_fields() -> frozenset[str]:
    """The names of the fields of the three option structs, their nested structs included."""
    names: set[str] = set()

    def fields_of(record: ci.Cursor) -> None:
        for member in record.get_children():
            if member.kind == ci.CursorKind.FIELD_DECL:
                names.add(member.spelling)
            elif member.kind in RECORD_KINDS and member.is_definition():
                fields_of(member)

    for header in OPTION_HEADERS:
        unit = ci.Index.create().parse(str(header), args=parse_args())
        for cursor in _walk(unit.cursor, header):
            if cursor.kind in RECORD_KINDS and cursor.is_definition() and cursor.spelling in OPTION_STRUCTS:
                fields_of(cursor)
    return frozenset(names)


def code_of(page: str) -> str:
    """What the page writes as code: its fenced blocks and its code spans."""
    fenced = re.findall(r"^```.*?^```", page, re.S | re.M)
    spans = re.findall(r"`[^`\n]+`", re.sub(r"^```.*?^```", "", page, flags=re.S | re.M))
    return "\n".join(fenced + spans)


def missing(names: frozenset[str], code: str) -> list[str]:
    return sorted(n for n in names if not re.search(rf"(?<![A-Za-z0-9_]){re.escape(n)}(?![A-Za-z0-9_])", code))


def test_the_readers_find_the_surface():
    """A guard on the readers: a parse that fails silently would make the coverage tests pass on nothing."""
    members, fields = public_members(), option_fields()
    assert {"init", "run", "stop", "receive", "create_register", "Options"} <= members
    assert "Commpass" not in members and not any(name.startswith("operator") for name in members)
    assert {"backend", "log_level", "isolation_level", "plane"} <= fields


def test_every_public_member_of_the_facade_is_on_the_api_page():
    absent = missing(public_members(), code_of(PAGE.read_text()))
    assert absent == [], f"public members of include/commpass.h the API page does not name: {absent}"


def test_every_option_field_is_on_the_api_page():
    absent = missing(option_fields(), code_of(PAGE.read_text()))
    assert absent == [], f"fields of the option structs the API page does not name: {absent}"
