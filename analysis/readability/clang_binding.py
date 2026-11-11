"""The clang binding the checks parse with, made to behave alike from the one of clang 18 to the current one.

Ubuntu 24.04 ships the binding of clang 18, and the workflow runs on it. Two things differ there:

- `Cursor.specialized_template` does not exist. `specialized_template()` asks the library call under it.
- The binding has no name for some kinds its own library returns: a `requires` expression is kind 154, a concept's
  specialisation 153. `Cursor.kind` then raises, and a walk over a function body that holds one stops there.
  `tolerate_unnamed_kinds()` gives such a kind a value without a name. It equals none of the named kinds, so a check
  walks past it.
- The library attaches no doc comment to a function template written with an `auto` parameter. `doc_comment()`
  reads the text above such a declaration when the library gives nothing.

A check imports `ci` from here, and the import applies the second.
"""

from __future__ import annotations

import functools
from pathlib import Path

import clang.cindex as ci


def specialized_template(cursor: ci.Cursor) -> ci.Cursor | None:
    """The class template `cursor` specialises, or None when it specialises none.

    The older binding turns the library's null cursor into None by itself, and the newer one leaves that to its
    property, so both answers are handled here.
    """
    template = ci.conf.lib.clang_getSpecializedCursorTemplate(cursor)
    if template is None or template == ci.conf.lib.clang_getNullCursor():
        return None
    template._tu = cursor._tu  # a cursor keeps its translation unit alive
    return template


@functools.cache
def _lines_of(path: str) -> tuple[str, ...]:
    return tuple(Path(path).read_text(errors="replace").split("\n"))


def _comment_above(cursor: ci.Cursor) -> str | None:
    """The comment that ends on the line right above the declaration, attribute lines aside: a block or `//` lines."""
    # The library of clang 18 gives such a template no extent at all: its name's line then stands for its first.
    start = cursor.extent.start if cursor.extent.start.file is not None else cursor.location
    if start.file is None:
        return None
    lines = _lines_of(start.file.name)
    last = start.line - 2  # the index of the line above the declaration's first
    while last >= 0 and lines[last].strip().startswith("[[") and lines[last].strip().endswith("]]"):
        last -= 1  # an attribute on a line of its own belongs to the declaration
    if last < 0:
        return None

    first = last
    if lines[last].rstrip().endswith("*/"):
        while first > 0 and "/*" not in lines[first]:
            first -= 1
    elif lines[last].lstrip().startswith("//"):
        while first > 0 and lines[first - 1].lstrip().startswith("//"):
            first -= 1
    else:
        return None
    return "\n".join(lines[first : last + 1]).strip()


def doc_comment(cursor: ci.Cursor) -> str | None:
    """The comment the declaration under `cursor` carries, as the library attaches it.

    The library of clang 18 attaches none to a function template written with an `auto` parameter. For a function
    template the text above the declaration is therefore read when the library gives nothing.
    """
    comment = cursor.raw_comment
    if not comment and cursor.kind == ci.CursorKind.FUNCTION_TEMPLATE:
        return _comment_above(cursor)
    return comment


def tolerate_unnamed_kinds() -> None:
    """Make `Cursor.kind` answer for a kind the binding has no name for, where the binding would raise."""
    registry = getattr(ci.CursorKind, "_kinds", None)
    if not isinstance(registry, list) or getattr(ci.CursorKind, "_tolerates_unnamed", False):
        return  # a binding whose kinds are a standard enumeration names every kind of its library
    named = ci.CursorKind.from_id.__func__

    def from_id(cls: type, number: int) -> ci.CursorKind:
        try:
            return named(cls, number)
        except ValueError:
            return cls(number)  # the new value registers itself: the next lookup finds it

    ci.CursorKind.from_id = classmethod(from_id)
    ci.CursorKind._tolerates_unnamed = True


tolerate_unnamed_kinds()
