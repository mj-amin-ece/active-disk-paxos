"""The clang binding as the checks need it (`clang_binding.py`), under whatever binding this interpreter has.

The workflow's runner has the binding of clang 18, a developer's machine a newer one. These tests fail under the
older binding without the module, and pass under both with it.
"""

from __future__ import annotations

import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).parent))
try:
    from clang_binding import ci, specialized_template
except ImportError:
    pytest.skip("clang.cindex is not available in this interpreter", allow_module_level=True)

CONSTRAINED = """
template<typename T>
concept Sized = requires(T value) { value.size(); };

template<typename T>
int size_or_zero(const T &value) {
  if constexpr (requires { value.size(); }) {
    return static_cast<int>(value.size());
  }
  return Sized<T> ? 1 : 0;
}
"""

TEMPLATES = """
template<typename T>
struct Base { virtual int size() const; };
struct Plain { virtual int size() const; };
struct FromTemplate : Base<int> {};
struct FromPlain : Plain {};
"""


def parse(tmp_path: Path, source: str) -> ci.TranslationUnit:
    unit = tmp_path / "unit.cpp"
    unit.write_text(source)
    return ci.Index.create().parse(str(unit), args=["-std=c++20"])


def walk(cursor: ci.Cursor):
    yield cursor
    for child in cursor.get_children():
        yield from walk(child)


def test_a_walk_reads_the_kind_of_every_cursor_of_a_constrained_function(tmp_path: Path):
    """A `requires` expression and a concept's specialisation are kinds the binding of clang 18 has no name for."""
    kinds = [cursor.kind for cursor in walk(parse(tmp_path, CONSTRAINED).cursor)]
    assert ci.CursorKind.FUNCTION_TEMPLATE in kinds
    assert ci.CursorKind.RETURN_STMT in kinds, "the walk went through the body, past the requires expression"


def base_of(unit: ci.TranslationUnit, name: str) -> ci.Cursor:
    derived = next(c for c in unit.cursor.get_children() if c.spelling == name)
    specifier = next(c for c in derived.get_children() if c.kind == ci.CursorKind.CXX_BASE_SPECIFIER)
    return specifier.type.get_declaration()


def test_the_primary_template_of_a_specialised_base_is_found(tmp_path: Path):
    unit = parse(tmp_path, TEMPLATES)
    template = specialized_template(base_of(unit, "FromTemplate"))
    assert template is not None and template.spelling == "Base"
    assert [c.spelling for c in template.get_children() if c.kind == ci.CursorKind.CXX_METHOD] == ["size"]


def test_a_class_that_specialises_nothing_has_no_primary_template(tmp_path: Path):
    assert specialized_template(base_of(parse(tmp_path, TEMPLATES), "FromPlain")) is None
