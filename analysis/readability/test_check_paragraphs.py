"""The paragraph check's own tests: a function body keeps no long run of lines without a blank line."""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

import pytest

try:
    import clang.cindex  # noqa: F401  (the binding of the system interpreter, matching its libclang)
except ImportError:  # the uv environment has no binding: this file runs under `python3 -m pytest analysis/readability`
    pytest.skip("clang.cindex is not available in this interpreter", allow_module_level=True)

sys.path.insert(0, str(Path(__file__).parent))
import check_paragraphs

SCRIPT = Path(__file__).parent / "check_paragraphs.py"
ARGS = check_paragraphs.parse_args()
LIMIT = check_paragraphs.MAX_RUN


def statements(count: int) -> str:
    return "".join(f"  total += {n};\n" for n in range(count))


def body(inside: str) -> str:
    return f"int sum() {{\n  int total = 0;\n{inside}  return total;\n}}\n"


def runs_of(tmp_path: Path, source: str) -> list[tuple[int, int, str]]:
    path = tmp_path / "sample.cpp"
    path.write_text(source)
    return check_paragraphs.long_runs(path, ARGS)


def test_a_body_at_the_limit_passes_and_one_line_more_is_refused(tmp_path: Path):
    """The two fixed lines of the helper's body count: the limit is on every line between the braces."""
    assert runs_of(tmp_path, body(statements(LIMIT - 2))) == []
    assert runs_of(tmp_path, body(statements(LIMIT - 1))) == [(2, LIMIT + 1, "sum")]


def test_a_blank_line_between_two_steps_ends_the_run(tmp_path: Path):
    two_steps = statements(LIMIT - 2) + "\n" + statements(LIMIT - 2)
    assert runs_of(tmp_path, body(two_steps)) == []


def test_a_comment_line_is_part_of_the_run(tmp_path: Path):
    """A comment does not separate two steps for the eye: the blank line does."""
    commented = statements(LIMIT - 2) + "  // the second step\n" + statements(2)
    found = runs_of(tmp_path, body(commented))
    assert len(found) == 1 and found[0][2] == "sum"


def test_a_table_of_one_line_cases_is_not_a_run(tmp_path: Path):
    cases = "".join(f'    case {n}: return "{n}";\n' for n in range(3 * LIMIT))
    source = f'const char *name(int code) {{\n  switch (code) {{\n{cases}    default: return "?";\n  }}\n}}\n'
    assert runs_of(tmp_path, source) == []


def test_the_lines_of_a_multi_line_string_are_not_counted(tmp_path: Path):
    """A raw string is one value. A blank line inside it would change the text, so its lines are skipped."""
    text = "".join(f"line {n}\n" for n in range(3 * LIMIT))
    source = f'const char *text() {{\n  const char *value = R"({text})";\n  return value;\n}}\n'
    assert runs_of(tmp_path, source) == []


def test_declarations_outside_a_function_are_not_bodies(tmp_path: Path):
    members = "".join(f"  int member{n};\n" for n in range(3 * LIMIT))
    assert runs_of(tmp_path, f"struct Wide {{\n{members}}};\n") == []


def test_a_lambda_is_read_with_the_function_around_it(tmp_path: Path):
    lambda_body = "  auto add = [&] {\n" + statements(LIMIT) + "  };\n  add();\n"
    found = runs_of(tmp_path, body(lambda_body))
    assert [name for _, _, name in found] == ["sum"]


def test_the_script_prints_one_line_per_finding_and_exits_by_them(tmp_path: Path):
    path = tmp_path / "sample.cpp"
    path.write_text(body(statements(LIMIT)))
    refused = subprocess.run([sys.executable, str(SCRIPT), str(path)], capture_output=True, text=True, check=False)
    assert refused.returncode == 1
    assert refused.stdout.splitlines() == [
        f"{path}:2: paragraph: {LIMIT + 2} lines without a blank line in `sum` (at most {LIMIT})"
    ]
    path.write_text(body(statements(3)))
    passed = subprocess.run([sys.executable, str(SCRIPT), str(path)], capture_output=True, text=True, check=False)
    assert passed.returncode == 0 and passed.stdout == ""
