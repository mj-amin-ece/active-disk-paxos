"""The comment check's own tests: the head comment of a file and the doc block of a reachable callable."""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

import pytest

try:
    import clang.cindex  # noqa: F401  (the system interpreter's binding, matching its libclang)
except ImportError:  # the uv environment has no binding: this file runs under `python3 -m pytest analysis/readability`
    pytest.skip("clang.cindex is not available in this interpreter", allow_module_level=True)

sys.path.insert(0, str(Path(__file__).parent))
import check_comments

SCRIPT = Path(__file__).parent / "check_comments.py"

FIXTURES = Path(__file__).parent / "fixtures"
ARGS = check_comments.parse_args()


def names(path: Path) -> list[str]:
    return [name for _, name in check_comments.undocumented(path, ARGS)]


def test_a_file_without_a_head_comment_is_refused():
    assert check_comments.head_comment(FIXTURES / "no_head.h") is not None


def test_a_one_line_head_is_refused():
    finding = check_comments.head_comment(FIXTURES / "one_line_head.h")
    assert finding is not None and "two lines or more" in finding


def test_a_documented_file_passes():
    assert check_comments.head_comment(FIXTURES / "documented.h") is None
    assert names(FIXTURES / "documented.h") == []


def test_an_undocumented_public_method_is_refused():
    assert names(FIXTURES / "undocumented_method.h") == ["Counter::reset"]


def test_a_function_template_with_an_auto_parameter_is_judged_by_the_text_above_it():
    """The library of clang 18 attaches no doc comment to a function template written with an `auto` parameter, the
    current one does. The check reads the text above such a declaration when the library gives nothing, so both
    report the same two."""
    assert names(FIXTURES / "abbreviated_template.h") == ["undocumented_count_of", "Holder::take_undocumented"]


def test_the_parse_finds_the_headers_a_test_includes_by_their_bare_name(tmp_path: Path):
    """A test includes the support headers, the protocol cores and the clean programs by name. Without their
    directories on the parse path more than half of the test sources were read with a header missing. An operation
    on a value whose type such a header declares was then judged by no check."""
    unit = tmp_path / "unit.cpp"
    unit.write_text('#include "privilege.h"\n#include "abd_shared.h"\n#include "c_abd.h"\n')
    parsed = check_comments.ci.Index.create().parse(str(unit), args=ARGS)
    missing = [d.spelling for d in parsed.diagnostics if "file not found" in d.spelling]
    assert not [m for m in missing if "privilege.h" in m or "abd_shared.h" in m or "c_abd.h" in m], missing


def test_a_trivial_accessor_is_allowed():
    assert names(FIXTURES / "trivial_accessor.h") == []


def test_a_one_line_body_that_computes_is_not_a_trivial_accessor():
    assert names(FIXTURES / "computing_accessor.h") == ["Counter::next", "Counter::level"]


def test_a_detail_namespace_and_defaulted_members_are_allowed():
    assert names(FIXTURES / "detail_namespace.h") == []


def test_a_long_src_function_without_a_block_is_refused():
    assert names(FIXTURES / "long_function.cpp") == ["run"]
    assert names(FIXTURES / "short_function.cpp") == []


def test_the_enabled_directories_are_checked(tmp_path: Path):
    """The CLI over a directory list: exit 1 and the file named, so a new file is caught."""
    (tmp_path / "include" / "fx").mkdir(parents=True)
    (tmp_path / "include" / "fx" / "no_head.h").write_text((FIXTURES / "no_head.h").read_text())
    (tmp_path / "include" / "fx" / "documented.h").write_text((FIXTURES / "documented.h").read_text())
    run = subprocess.run(
        [sys.executable, str(Path(__file__).parent / "check_comments.py"), "--root", str(tmp_path), "fx"],
        capture_output=True,
        text=True,
        check=False,
    )
    assert run.returncode == 1
    assert "include/fx/no_head.h:1: head-comment: missing" in run.stdout and "documented.h" not in run.stdout


def test_an_override_of_a_documented_virtual_is_allowed():  # fixtures/override_method.h: `size() const override;` under a documented base
    assert names(FIXTURES / "override_method.h") == []


def test_an_override_of_an_undocumented_virtual_needs_a_block():
    """The exemption is the base's block: an override of a virtual without one inherits no contract, so both are
    findings."""
    assert names(FIXTURES / "override_undocumented_base.h") == ["Base::size", "Derived::size"]


def test_an_override_whose_undocumented_virtual_is_two_levels_up_needs_a_block():
    """A middle class that redeclares nothing must not grant the exemption; the nearest declaring ancestor decides,
    however far up."""
    assert names(FIXTURES / "override_two_levels.h") == ["Root::size", "Derived::size"]


def test_an_override_of_a_template_bases_virtual_is_judged_by_the_primary_template():
    """A base that is a class template's specialisation has no declarations on its own cursor; the primary template's
    decide (`OwnedBuffer : BaseBuffer<uint8_t>`)."""
    assert names(FIXTURES / "override_of_template_base.h") == ["Base::size", "Derived::size"]


def test_a_private_nested_class_is_not_reachable():
    """The public members of a class nested under `private:` are no reader's to reach."""
    assert names(FIXTURES / "private_nested_class.h") == []


def test_a_friend_function_defined_in_class_is_visited():
    """A friend function defined in the class is a free function a reader reaches.

    A friend declaration names a function or a class declared elsewhere and is not a finding.
    """
    assert names(FIXTURES / "friend_definition.h") == ["swap"]


def test_the_default_mode_covers_the_whole_scope_when_every_directory_is_enabled():
    """Every entry is enabled (the facade, the programs and the protocol cores included): the default run and `--all`
    name the same files, and the tests are outside both."""
    default = check_comments.files_of(check_comments.ROOT, check_comments.ENABLED, False)
    assert default == check_comments.files_of(check_comments.ROOT, [], True)
    assert all("/tests/" not in str(path) for path in default)


# The tests and the embedded C programs are in the check's reach.
def test_a_gtest_body_needs_no_doc_block():
    """`TEST(Suite, Name)` expands to a class `Suite_Name_Test` whose `TestBody` the test writes.

    The name of the test is its documentation; a helper of the same length still needs its block.
    """
    found = check_comments.undocumented(FIXTURES / "gtest_body.cpp", check_comments.parse_args())
    assert [name for _, name in found] == ["helper_without_a_block"]


def test_a_c_source_is_parsed_as_c():
    found = check_comments.undocumented(FIXTURES / "program.c", check_comments.parse_args_for(FIXTURES / "program.c"))
    assert [name for _, name in found] == ["undocumented_long_function"]


def test_report_mode_counts_the_findings_per_entry(tmp_path: Path):
    (tmp_path / "tests" / "unit").mkdir(parents=True)
    (tmp_path / "include").mkdir()
    (tmp_path / "tests" / "unit" / "a_test.cpp").write_text("int x;\n")  # no head comment
    run = subprocess.run(
        [sys.executable, str(SCRIPT), "--root", str(tmp_path), "--report", "tests"],
        capture_output=True,
        text=True,
        check=False,
    )
    assert run.returncode == 0, run.stderr
    assert "tests: 1 findings (head-comment 1)" in run.stdout


def test_a_doc_block_glued_to_the_declaration_above_is_refused(tmp_path: Path):
    """A stack of documented declarations with no blank line between them reads as one block. The formatter spaces
    definitions and leaves declarations alone, so the check asks for the blank line itself."""
    header = tmp_path / "stack.h"
    header.write_text(
        "/*\n * A stack of two members.\n * Second line of the head.\n */\n"
        "struct Stack {\n"
        "  /** The first member. */\n"
        "  int first();\n"
        "  /** The second member, glued to the first. */\n"
        "  int second();\n"
        "\n"
        "  /** The third member, spaced. */\n"
        "  int third();\n"
        "  int fourth;  ///< a trailer is not a block\n"
        "};\n"
    )
    assert check_comments.glued_doc_blocks(header) == [8]


def test_a_doc_block_glued_to_a_wrapped_declaration_is_refused(tmp_path: Path):
    """A declaration the formatter wrapped ends on a continuation line, indented deeper than the block under it. The
    block is as glued to it as to a declaration of one line."""
    header = tmp_path / "wrapped.h"
    header.write_text(
        "/*\n * Two functions, the first wrapped.\n * Second line of the head.\n */\n"
        "struct Wrapped {\n"
        "  /** The first function. */\n"
        "  int first(int a_long_parameter,\n"
        "            int another_long_parameter);\n"
        "  /** The second function, glued to the wrapped one. */\n"
        "  int second();\n"
        "\n"
        "  int third(int a_long_parameter,\n"
        "            int another_long_parameter);\n"
        "\n"
        "  /** The fourth function, spaced. */\n"
        "  int fourth();\n"
        "};\n"
    )
    assert check_comments.glued_doc_blocks(header) == [9]


def test_a_doc_block_glued_to_a_declaration_with_a_trailer_is_refused(tmp_path: Path):
    """A trailing comment after the semicolon does not make the declaration less of one: the block under it is glued."""
    header = tmp_path / "trailer.h"
    header.write_text(
        "/*\n * A member with a trailer, then a documented one.\n * Second line of the head.\n */\n"
        "struct Trailer {\n"
        "  int first;  ///< the first member\n"
        "  /** The second member, glued to the first. */\n"
        "  int second;\n"
        '  const char *text = "a // b";  // a string that holds two slashes\n'
        "  /** The fourth member, glued too. */\n"
        "  int fourth;\n"
        "  // a comment line of its own is not a declaration\n"
        "  /** The fifth member. */\n"
        "  int fifth;\n"
        "};\n"
    )
    assert check_comments.glued_doc_blocks(header) == [7, 10]
