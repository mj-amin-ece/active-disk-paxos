"""`check_abbreviations.py` as a script: a group of files can be checked with it before its directory is enabled.

It applies the regex and the stripper `test_abbreviations.py` applies to the enabled entries, over the entries given on
the command line.
"""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).parent))
import check_abbreviations  # noqa: E402

SCRIPT = Path(__file__).parent / "check_abbreviations.py"


def _tree(root: Path, header: str, source: str) -> None:
    (root / "include" / "foo").mkdir(parents=True)
    (root / "src" / "foo").mkdir(parents=True)
    (root / "include" / "foo" / "x.h").write_text(header)
    (root / "src" / "foo" / "y.cpp").write_text(source)


def test_a_directory_with_an_abbreviation_is_refused(tmp_path: Path):
    _tree(tmp_path, "int idx = 0;\n", "int f() {\n  char buf[4];\n  return buf[0];\n}\n")
    assert check_abbreviations.hits(check_abbreviations.files_of(tmp_path, ["foo"]), tmp_path) == [
        "include/foo/x.h:1: idx (idx)",
        "src/foo/y.cpp:2: buf (buf)",
        "src/foo/y.cpp:3: buf (buf)",
    ]


def test_a_field_access_and_a_call_are_allowed(tmp_path: Path):
    _tree(
        tmp_path,
        "// the kernel's buf and idx\n",
        'int g(S *p, S &s) {\n  return p->len + s.len + len() + sizeof("ptr");\n}\n',
    )
    assert check_abbreviations.hits(check_abbreviations.files_of(tmp_path, ["foo"]), tmp_path) == []


def test_the_cli_names_the_line(tmp_path: Path):
    _tree(tmp_path, "void h(int ret);\n", "")
    run = subprocess.run(
        [sys.executable, str(SCRIPT), "--root", str(tmp_path), "foo"], capture_output=True, text=True, check=False
    )
    assert run.returncode == 1
    assert run.stdout.splitlines() == ["include/foo/x.h:1: ret (ret)"]
    clean = subprocess.run(
        [sys.executable, str(SCRIPT), "--root", str(tmp_path), "bar"], capture_output=True, text=True, check=False
    )
    assert clean.returncode == 0 and clean.stdout == ""


# The matcher reads the segments of a snake_case identifier, so a prefixed member hides nothing. The reported words
# are counted, and fail a run only in an entry of `SEGMENTS_ENFORCED`. The directories of the tests are read and
# reported.
def test_a_prefixed_member_segment_is_found(tmp_path: Path):
    _tree(tmp_path, "struct S { int m_ctx; int m_rmem; };\n", "")
    found = check_abbreviations.hits(
        check_abbreviations.files_of(tmp_path, ["foo"]), tmp_path, words={"ctx", "rmem"}, segments=True
    )
    assert found == ["include/foo/x.h:1: ctx (m_ctx)", "include/foo/x.h:1: rmem (m_rmem)"]


def test_a_snake_case_segment_is_found_and_a_whole_word_too(tmp_path: Path):
    _tree(tmp_path, "int hb_arg; int t_real; int obs_s; int hb;\n", "")
    found = check_abbreviations.hits(
        check_abbreviations.files_of(tmp_path, ["foo"]), tmp_path, words={"hb", "obs", "real"}, segments=True
    )
    assert found == [
        "include/foo/x.h:1: hb (hb_arg)",
        "include/foo/x.h:1: real (t_real)",
        "include/foo/x.h:1: obs (obs_s)",
        "include/foo/x.h:1: hb (hb)",
    ]


def test_the_fields_words_are_never_flagged(tmp_path: Path):
    _tree(tmp_path, "int fd; int m_qp; int argc;\n", "")
    assert (
        check_abbreviations.hits(
            check_abbreviations.files_of(tmp_path, ["foo"]), tmp_path, words={"fd", "qp", "argc"}, segments=True
        )
        == []
    )
    assert not (check_abbreviations.ABBREVIATIONS & check_abbreviations.ALLOWED)
    assert not (check_abbreviations.REPORTED_ABBREVIATIONS & check_abbreviations.ALLOWED)


def test_a_standard_name_whose_segment_is_an_abbreviation_is_left_alone(tmp_path: Path):
    _tree(tmp_path, "std::shared_ptr<int> p; std::ptrdiff_t d; int value_len;\n", "")
    found = check_abbreviations.hits(check_abbreviations.files_of(tmp_path, ["foo"]), tmp_path, segments=True)
    assert found == ["include/foo/x.h:1: len (value_len)"], (
        "the project's own name is found; the standard library's are not its to rename"
    )


def test_the_reported_words_are_counted_and_the_enforced_ones_fail_the_report(tmp_path: Path):
    """A word of the second list inside a segment is counted. A word of the first list as a name fails the run in both
    modes: the report is the run of the gate."""
    _tree(tmp_path, "int m_ctx; int idx;\n", "")
    enforced = subprocess.run(
        [sys.executable, str(SCRIPT), "--root", str(tmp_path), "foo"], capture_output=True, text=True, check=False
    )
    assert enforced.returncode == 1 and enforced.stdout.splitlines() == ["include/foo/x.h:1: idx (idx)"]
    report = subprocess.run(
        [sys.executable, str(SCRIPT), "--root", str(tmp_path), "--report", "foo"],
        capture_output=True,
        text=True,
        check=False,
    )
    assert report.returncode == 1
    assert report.stdout.splitlines() == [
        "foo: enforced 1 (idx 1), reported 1 (ctx 1)",
        "include/foo/x.h:1: idx (idx)",
    ]


def test_the_tests_directories_are_entries_of_the_scope(tmp_path: Path):
    for d in ("tests/unit/net", "tests/support", "examples/protocols/tests", "examples/clean/tests"):
        (tmp_path / d).mkdir(parents=True)
    (tmp_path / "tests" / "unit" / "net" / "a_test.cpp").write_text("int idx;\n")
    (tmp_path / "tests" / "support" / "rig.h").write_text("int buf;\n")
    (tmp_path / "examples" / "protocols" / "tests" / "b_test.cpp").write_text("int len;\n")
    (tmp_path / "examples" / "clean" / "tests" / "c_test.cpp").write_text("int ret;\n")
    from enabled import TEST_ENTRIES

    found = check_abbreviations.hits(check_abbreviations.files_of(tmp_path, TEST_ENTRIES), tmp_path)
    assert found == [
        "examples/clean/tests/c_test.cpp:1: ret (ret)",
        "examples/protocols/tests/b_test.cpp:1: len (len)",
        "tests/support/rig.h:1: buf (buf)",
        "tests/unit/net/a_test.cpp:1: idx (idx)",
    ]


def test_the_line_number_survives_a_block_comment_above(tmp_path: Path):
    _tree(tmp_path, "/*\n * two lines\n */\nint idx;\n", "")
    assert check_abbreviations.hits(check_abbreviations.files_of(tmp_path, ["foo"]), tmp_path) == [
        "include/foo/x.h:4: idx (idx)"
    ]


# An entry in `SEGMENTS_ENFORCED` enforces the segment rule too. `impl` is the language's idiom for the half of a
# template that is not a template, and is allowed.
def test_an_entry_in_segments_enforced_fails_on_a_segment_hit(tmp_path: Path, monkeypatch):
    _tree(tmp_path, "struct S { int m_ctx; };\n", "")
    monkeypatch.setenv("HYGIENE_SEGMENTS_ENFORCED", "foo")
    enforced = subprocess.run(
        [sys.executable, str(SCRIPT), "--root", str(tmp_path), "foo"], capture_output=True, text=True, check=False
    )
    assert enforced.returncode == 1 and enforced.stdout.splitlines() == ["include/foo/x.h:1: ctx (m_ctx)"]
    monkeypatch.setenv("HYGIENE_SEGMENTS_ENFORCED", "")
    reported = subprocess.run(
        [sys.executable, str(SCRIPT), "--root", str(tmp_path), "foo"], capture_output=True, text=True, check=False
    )
    assert reported.returncode == 0 and reported.stdout == ""
    report = subprocess.run(
        [sys.executable, str(SCRIPT), "--root", str(tmp_path), "--report", "foo"],
        capture_output=True,
        text=True,
        check=False,
    )
    assert "reported 1 (ctx 1)" in report.stdout and report.returncode == 0
    # The report is the one run of the gate: it exits by the enforced lists, as the bit-operation check's does.
    monkeypatch.setenv("HYGIENE_SEGMENTS_ENFORCED", "foo")
    gated = subprocess.run(
        [sys.executable, str(SCRIPT), "--root", str(tmp_path), "--report", "foo"],
        capture_output=True,
        text=True,
        check=False,
    )
    assert gated.returncode == 1 and "foo: " in gated.stdout


def test_impl_is_allowed_as_the_languages_idiom(tmp_path: Path):
    _tree(tmp_path, "void register_impl(); struct Impl; int m_impl;\n", "")
    found = check_abbreviations.hits(
        check_abbreviations.files_of(tmp_path, ["foo"]),
        tmp_path,
        check_abbreviations.ABBREVIATIONS | check_abbreviations.REPORTED_ABBREVIATIONS,
        segments=True,
    )
    assert found == []


def test_the_tests_entries_enforce_the_segment_rule():
    """The tests are read as often as the code they pin: their three entries are in the enforced list."""
    from enabled import TEST_ENTRIES

    assert set(TEST_ENTRIES) <= set(check_abbreviations.SEGMENTS_ENFORCED)
