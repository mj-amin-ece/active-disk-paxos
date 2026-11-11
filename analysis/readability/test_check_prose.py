"""The prose check: the mechanical tells of machine-written prose refused in comments, doc blocks and pages; the rest
is the reviewer's."""

import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
FIXTURES = HERE / "fixtures" / "prose"


def run(*args: str, root: Path = ROOT) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(HERE / "check_prose.py"), "--root", str(root), *args],
        capture_output=True,
        text=True,
        check=False,
    )


def findings(*paths: str) -> list[str]:
    return [line for line in run(*[str(FIXTURES / p) for p in paths]).stdout.splitlines() if ": prose: " in line]


def at(lines: list[str], name: str, line: int) -> list[str]:
    return [hit for hit in lines if f"{name}:{line}: prose: " in hit]


def line_of(name: str, needle: str) -> int:
    """The 1-based line of the fixture that holds `needle` (the tests locate lines by content, not by counting)."""
    for i, text in enumerate((FIXTURES / name).read_text().splitlines(), start=1):
        if needle in text:
            return i
    raise AssertionError(f"{name} has no line with {needle!r}")


def test_a_dash_as_punctuation_is_refused_in_a_comment_and_not_in_a_flag_or_a_code_span():
    found = findings("header.h")
    assert any("dash" in hit for hit in at(found, "header.h", line_of("header.h", "The loop -- the first"))), found
    assert not at(found, "header.h", line_of("header.h", "--execute-replicas")), "a flag and a code span are not dashes"
    assert not at(found, "header.h", line_of("header.h", "not_a_comment")), "a string literal is not read"


def test_a_history_reference_is_refused():
    found = at(findings("header.h"), "header.h", line_of("header.h", "Added in phase 4"))
    text = " ".join(found)
    for token in ("phase 4", "R179", "parity 3", "part B", "offload readiness", "F-10.6", "I-2", "X-3", "G7", "R5"):
        assert token in text, (token, found)
    # The record's documents and its numbered milestones are history too; their look-alikes are not.
    named = " ".join(at(findings("header.h"), "header.h", line_of("header.h", "as the cleanup spec asks")))
    assert "cleanup spec" in named and "milestone 1" in named, named
    assert not at(findings("header.h"), "header.h", line_of("header.h", "The offload plane and a milestone"))
    # A phase written with a hyphen is the same reference; a protocol's phases are not.
    hyphenated = " ".join(at(findings("header.h"), "header.h", line_of("header.h", "as the phase-3 review found")))
    assert "history" in hyphenated and "phase-3" in hyphenated, hyphenated
    assert not at(findings("header.h"), "header.h", line_of("header.h", "A two-phase protocol"))


def test_a_sentence_over_thirty_words_is_refused_and_a_code_span_is_one_word():
    found = findings("header.h")
    assert any("length" in hit for hit in at(found, "header.h", line_of("header.h", "far more than thirty")))
    assert not at(found, "header.h", line_of("header.h", "code span with a period")), (
        "the code spans with periods make one short sentence"
    )


def test_a_parameter_line_is_its_own_sentence():
    found = findings("header.h")
    assert found, "the check ran and found the fixture's other tells"
    first, last = (
        line_of("header.h", "Posts a read of the peer"),
        line_of("header.h", "int parameter_lines_are_sentences"),
    )
    block = [hit for hit in found if hit.split(":")[0].endswith("header.h") and first <= int(hit.split(":")[1]) <= last]
    assert not any("length" in hit for hit in block), block


def test_nested_parentheses_and_three_possessives_are_refused():
    found = findings("header.h")
    assert any("nesting" in hit for hit in at(found, "header.h", line_of("header.h", "The slot (the batch")))
    assert any("possessive" in hit for hit in at(found, "header.h", line_of("header.h", "slot's timer's batch's")))


def test_throws_in_another_form_is_refused():
    assert any(
        "throws" in hit
        for hit in at(findings("header.h"), "header.h", line_of("header.h", "EnvironmentError(PeerUnreachable)"))
    )


def test_a_triple_slash_run_is_refused_and_an_enumerator_trailer_is_read():
    found = findings("header.h")
    assert any("triple-slash" in hit for hit in at(found, "header.h", line_of("header.h", "A run of three")))
    assert any("dash" in hit for hit in at(found, "header.h", line_of("header.h", "trailing doc is read"))), (
        "the ///< trailer is a doc comment"
    )


def test_a_line_number_reference_is_refused_in_the_pages_and_allowed_elsewhere(tmp_path: Path):
    pages = tmp_path / "docs" / "internal"
    pages.mkdir(parents=True)
    (pages / "page.md").write_text((FIXTURES / "page.md").read_text())
    record = tmp_path / "docs" / "design"
    record.mkdir()
    (record / "note.md").write_text("See `engine.cpp:123`.\n")
    out = run(str(pages / "page.md"), str(record / "note.md"), root=tmp_path).stdout
    assert "page.md:10: prose: line-number" in out
    assert "note.md" not in out


def test_markdown_reads_prose_outside_fences_and_code_spans_and_inside_admonitions():
    found = findings("page.md")
    assert any("dash" in hit for hit in at(found, "page.md", line_of("page.md", "the em kind")))
    assert not any("dash" in hit for hit in at(found, "page.md", line_of("page.md", "`x -- y`"))), (
        "a code span in a table cell"
    )
    assert any("history" in hit for hit in at(found, "page.md", line_of("page.md", "| phase 4 |")))
    assert not at(found, "page.md", line_of("page.md", "nor is phase 9 here")), "a fence is not read"
    assert any("history" in hit for hit in at(found, "page.md", line_of("page.md", "This admonition is read"))), (
        "an admonition is read"
    )


def test_yaml_python_shell_and_cmake_comments_are_read_and_their_code_is_not():
    for name, dash_line, code_line in (
        ("module.py", 1, 6),
        ("play.yaml", 1, 4),
        ("script.sh", 2, 3),
        ("CMakeLists.txt", 1, 2),
    ):
        found = findings(name)
        assert any("dash" in hit for hit in at(found, name, dash_line)), (name, found)
        dashes_in_code = [hit for hit in at(found, name, code_line) if "dash" in hit]
        assert not dashes_in_code or name in ("script.sh", "CMakeLists.txt"), (name, found)


def test_report_mode_counts_per_directory_and_exits_zero():
    r = run("--report", str(FIXTURES))
    assert r.returncode == 0, r.stderr
    assert r.stdout.startswith("analysis: "), "the counts are grouped by the top-level directory under the root"
    assert "findings (" in r.stdout and "dash" in r.stdout and "history" in r.stdout


def test_enforced_directories_fail_and_the_others_report(tmp_path: Path, monkeypatch):
    enforced = tmp_path / "include"
    enforced.mkdir()
    (enforced / "a.h").write_text("/** The loop -- the first. */\nvoid f();\n")
    reported = tmp_path / "tests"
    reported.mkdir()
    (reported / "b.h").write_text("/** The loop -- the first. */\nvoid g();\n")
    monkeypatch.setenv("HYGIENE_PROSE_ENFORCED", "include")
    r = run(str(enforced / "a.h"), str(reported / "b.h"), root=tmp_path)
    assert r.returncode == 1
    assert "a.h:1: prose: dash" in r.stdout and "b.h:1: prose: dash" in r.stdout


# The edge cases of the readers: fences, list items, table cells, data literals, excluded trees, enforced prefixes.
def test_prose_between_two_fences_is_read_and_the_second_fence_is_not():
    found = findings("page.md")
    assert any("dash" in hit for hit in at(found, "page.md", line_of("page.md", "Prose between two fences"))), found
    assert not at(found, "page.md", line_of("page.md", "a second fence, phase 3 inside")), "the second fence is code"


def test_list_items_and_table_cells_are_their_own_sentences():
    found = findings("page.md")
    for needle in (
        "a list item with twelve words",
        "another item of the same length",
        "a third item of twelve words",
        "a first cell with a few words",
    ):
        assert not any("length" in hit for hit in at(found, "page.md", line_of("page.md", needle))), (needle, found)


def test_a_python_data_literal_is_not_a_docstring():
    found = findings("module.py")
    assert any("dash" in hit for hit in at(found, "module.py", 1)), "the module docstring is read"
    assert not at(found, "module.py", line_of("module.py", "DATA = ")), "a triple-quoted data literal is not prose"


def test_a_file_whose_name_starts_with_build_is_not_excluded():
    import hygiene_scope

    assert not hygiene_scope.is_excluded(ROOT / "docs" / "internal" / "getting-started" / "build-and-test.md")
    assert not hygiene_scope.is_excluded(ROOT / "ansible" / "commpass" / "build.yaml")
    assert hygiene_scope.is_excluded(ROOT / "build" / "debug" / "x.h")
    assert not hygiene_scope.is_excluded(ROOT / "build-release" / "x.h")  # only `build/` itself is excluded


def test_enforcement_reads_a_directory_prefix_not_the_top_level_alone(tmp_path: Path, monkeypatch):
    for d in ("include/utils", "include/net"):
        (tmp_path / d).mkdir(parents=True)
    (tmp_path / "include" / "utils" / "a.h").write_text("/** The loop -- the first. */\nvoid f();\n")
    (tmp_path / "include" / "net" / "b.h").write_text("/** The loop -- the first. */\nvoid g();\n")
    monkeypatch.setenv("HYGIENE_PROSE_ENFORCED", "include/utils")
    r = run(str(tmp_path / "include" / "utils" / "a.h"), str(tmp_path / "include" / "net" / "b.h"), root=tmp_path)
    assert r.returncode == 1 and "a.h:1: prose: dash" in r.stdout and "b.h:1: prose: dash" in r.stdout
    monkeypatch.setenv("HYGIENE_PROSE_ENFORCED", "include/net")
    assert run(str(tmp_path / "include" / "utils" / "a.h"), root=tmp_path).returncode == 0


def test_a_comments_list_items_are_their_own_sentences_and_a_code_example_is_not_read():
    """Each `- ` item in a doc block is its own sentence: joined, a list of three items reads as one of 51 words.

    The text between `\\code` and `\\endcode` is code, not prose.
    """
    found = findings("header.h")
    first, last = line_of("header.h", "A doc block with a list"), line_of("header.h", "void bullets_and_code")
    block = [hit for hit in found if hit.split(":")[0].endswith("header.h") and first <= int(hit.split(":")[1]) <= last]
    assert block == [], block


def test_a_markdown_link_is_its_text_so_its_url_is_not_nested_parentheses():
    """`(see [text](url))` is a link inside parentheses, a common idiom of the pages, not a nested parenthesis.

    The text of the link is read and its URL is not prose.
    """
    found = findings("page.md")
    assert not at(found, "page.md", line_of("page.md", "A link inside parentheses")), found


def test_a_sentence_may_start_with_a_code_span():
    """The tokenized copy a sentence is split on starts a code span with a capital letter.

    With lowercase letters alone, a sentence that starts with a code span (`remap_onto(fd)` copies...) joins the
    sentence before it, and the pair reads as one long sentence.
    """
    found = findings("page.md")
    assert not at(found, "page.md", line_of("page.md", "A sentence of about twenty words")), found


def test_an_enforced_entry_may_be_a_pattern_of_one_directory_level():
    """An entry may be a pattern whose `*` stays within one path component.

    `examples/*.cpp` is not `examples/protocols/tests/x.cpp`, so the examples can be enforced apart from their tests.
    """
    from hygiene_scope import is_enforced

    assert is_enforced("include/utils/error.h", ["include/utils"])
    assert not is_enforced("include/utilsx/error.h", ["include/utils"])
    assert is_enforced("examples/fd.cpp", ["examples/*.cpp"])
    assert not is_enforced("examples/protocols/tests/fd_test.cpp", ["examples/*.cpp"])
    assert is_enforced("examples/protocols/abd_core.h", ["examples/protocols/*.h"])
    assert not is_enforced("examples/protocols/tests/rig.h", ["examples/protocols/*.h"])
    assert is_enforced("docs/internal/examples.md", ["docs/internal/examples.md"])


def test_a_file_git_ignores_is_not_read_below_a_directory(tmp_path):
    """A generated file the repository ignores (an inventory written by `just inventory`) is not under maintenance, so a
    walk of its directory leaves it out. Naming the file itself still reads it."""
    import subprocess

    import hygiene_scope

    subprocess.run(["git", "init", "-q", str(tmp_path)], check=True)
    (tmp_path / ".gitignore").write_text("generated/*.yaml\n")
    (tmp_path / "generated").mkdir()
    kept = tmp_path / "generated" / "kept.md"
    ignored = tmp_path / "generated" / "made.yaml"
    kept.write_text("# kept\n")
    ignored.write_text("# made\n")
    assert hygiene_scope.files_of([tmp_path / "generated"], tmp_path) == [kept]
    assert hygiene_scope.files_of([ignored], tmp_path) == [ignored]
    # A name git would quote in its plain output (a space, a letter outside ASCII) is skipped all the same.
    (tmp_path / "generated" / "über made.yaml").write_text("# made\n")
    assert hygiene_scope.files_of([tmp_path / "generated"], tmp_path) == [kept]


def test_the_prose_fields_of_a_preset_are_read(tmp_path):
    """A preset says what its cluster is and what it is for in three string fields. They are prose a reader meets on
    the presets page and in a generated inventory, so the check reads them; no other string of the file is prose."""
    import hygiene_scope

    presets = tmp_path / "cloudlab" / "presets"
    presets.mkdir(parents=True)
    preset = presets / "sample.json"
    preset.write_text(
        "{\n"
        '  "name": "sample -- not prose",\n'
        '  "description": "Three nodes -- the smallest ring.",\n'
        '  "params": {"hardware": "xl170 -- not prose"},\n'
        '  "use_for": "development",\n'
        '  "served": "The study of the paper."\n'
        "}\n"
    )
    assert hygiene_scope.language_of(preset) == "preset"
    assert hygiene_scope.language_of(tmp_path / "cloudlab" / "results" / "schema.json") is None
    comments = hygiene_scope.comments_of(preset)
    assert [(c.pieces[0].line, c.pieces[0].text) for c in comments] == [
        (3, "Three nodes -- the smallest ring."),
        (5, "development"),
        (6, "The study of the paper."),
    ]


def test_the_hook_excludes_what_the_scope_excludes():
    """The hook hands the check the staged files by name, and a file named on the command line is read even when the
    scope excludes it. So the pattern of the hook must exclude every tracked file the scope does. A frozen text that
    reached the check through the hook would fail a run over the whole tree."""
    import re
    import subprocess

    import hygiene_scope
    import yaml

    config = yaml.safe_load((ROOT / ".pre-commit-config.yaml").read_text())
    hook = next(h for repo in config["repos"] for h in repo["hooks"] if h["id"] == "prose-check")
    files, exclude = re.compile(hook["files"]), re.compile(hook["exclude"])
    tracked = subprocess.run(["git", "-C", str(ROOT), "ls-files"], capture_output=True, text=True, check=True).stdout
    leaked = [
        path
        for path in tracked.splitlines()
        if hygiene_scope.is_excluded(ROOT / path) and files.search(path) and not exclude.search(path)
    ]
    assert leaked == []
