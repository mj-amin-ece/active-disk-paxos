"""The canonical pages cover what they are canonical for: the recipes, the example programs, the record lines.

Each test reads the names from the source of truth and looks for them on the page. A new recipe, program or record
without its line on the page fails here.
"""

from __future__ import annotations

import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PLAYS_PAGE = ROOT / "ansible" / "README.md"
BUILD_PAGE = ROOT / "docs" / "internal" / "getting-started" / "build-and-test.md"
VM_PAGE = ROOT / "docs" / "internal" / "getting-started" / "test-vm.md"
EXAMPLES_PAGE = ROOT / "docs" / "internal" / "examples.md"
RECORDS_PAGE = ROOT / "docs" / "internal" / "reference" / "records.md"
# The recipes a developer runs on a change: the build page names them too.
DEVELOPER_RECIPES = ("check", "check-ubuntu", "tidy", "push", "test", "local-debug", "local-release", "vm-check")
# A recipe header at the first column: a name, its parameters, a colon. An assignment has `:=` and is not one.
RECIPE = re.compile(r"^([a-z][a-z0-9-]*)(?:[ \t][^:\n]*)?:(?!=)", re.M)
# A record line starts with an upper-case prefix of at least two words joined by dashes, then a space and a key.
RECORD = re.compile(r'"((?:[A-Z][A-Z0-9]*-)+[A-Z][A-Z0-9]*)[ "]')
# A key of a record line inside a string literal: `name=`. A conversion of a format string (`%zu=`) is not one.
RECORD_KEY = re.compile(r"(?<![A-Za-z0-9_%-])([a-z][a-z0-9_]*)=")
STRING = re.compile(r'"((?:[^"\\]|\\.)*)"')


def recipes() -> list[str]:
    """The public recipes of the justfile, in file order (`default` only lists them)."""
    names = RECIPE.findall((ROOT / "justfile").read_text())
    return [name for name in names if name != "default"]


def named_as_recipe(name: str, page: str) -> bool:
    return re.search(rf"just\s+{re.escape(name)}(?![A-Za-z0-9-])", page) is not None


def example_programs() -> list[str]:
    """The programs under `examples/`: the top-level ones and the short ones of the paper."""
    top = sorted(p.stem for p in (ROOT / "examples").glob("*.cpp"))
    clean = sorted(p.stem for p in (ROOT / "examples" / "clean").glob("c_*.cpp"))
    return top + clean


def record_prefixes() -> list[str]:
    """The prefixes of the record lines the programs print, from the string literals of `examples/`."""
    found: set[str] = set()
    for path in sorted((ROOT / "examples").rglob("*")):
        if path.suffix in (".h", ".cpp") and "tests" not in path.parts:
            found.update(RECORD.findall(path.read_text()))
    return sorted(found)


def record_keys() -> dict[str, set[str]]:
    """The keys each record carries: every `key=` of the string literals in the statement that prints its prefix."""
    found: dict[str, set[str]] = {}
    for path in sorted((ROOT / "examples").rglob("*")):
        if path.suffix not in (".h", ".cpp") or "tests" in path.parts:
            continue
        text = path.read_text()
        for match in RECORD.finditer(text):
            statement = text[match.start() : text.find(";", match.start())]
            keys = {key for literal in STRING.findall(statement) for key in RECORD_KEY.findall(literal)}
            found.setdefault(match.group(1), set()).update(keys)
    return found


def test_the_readers_find_their_names():
    """A guard on the readers: a pattern that matches nothing would make the coverage tests pass on nothing."""
    assert {"check", "bootstrap", "vm-check", "matrix"} <= set(recipes()) and "default" not in recipes()
    assert {"pingpong", "fd", "vr", "c_abd"} <= set(example_programs())
    assert {"DSM-RESULT", "VR-RESULT", "FD-FP-SUMMARY"} <= set(record_prefixes())
    assert {"throughput_ops", "p50_us"} <= record_keys()["VR-RESULT"] and "zu" not in record_keys()["ATOMIC-BATCH"]


def test_every_recipe_is_on_the_plays_page():
    page = PLAYS_PAGE.read_text()
    absent = [name for name in recipes() if not named_as_recipe(name, page)]
    assert absent == [], f"recipes of the justfile that ansible/README.md does not name as `just <recipe>`: {absent}"


def test_the_recipes_of_a_change_are_on_the_build_page():
    page = BUILD_PAGE.read_text()
    absent = [name for name in DEVELOPER_RECIPES if not named_as_recipe(name, page)]
    assert absent == [], f"recipes a developer runs on a change that build-and-test.md does not name: {absent}"


def test_the_recipes_of_the_vm_are_on_the_vm_page():
    page = VM_PAGE.read_text()
    absent = [name for name in recipes() if name.startswith("vm-") and not named_as_recipe(name, page)]
    assert absent == [], f"VM recipes that test-vm.md does not name: {absent}"


def test_every_example_program_is_on_the_examples_page():
    page = EXAMPLES_PAGE.read_text()
    absent = [name for name in example_programs() if f"`{name}`" not in page and f"`{name}.cpp`" not in page]
    assert absent == [], f"programs under examples/ that examples.md does not name: {absent}"


def test_every_record_line_is_on_the_records_page():
    page = RECORDS_PAGE.read_text()
    absent = [prefix for prefix in record_prefixes() if prefix not in page]
    assert absent == [], f"record lines the programs print that records.md does not name: {absent}"


def test_every_key_of_a_record_is_on_the_records_page():
    """A key a program prints and the page does not name is a field a reader of a result file cannot look up."""
    page = RECORDS_PAGE.read_text()
    absent = [
        f"{prefix} {key}"
        for prefix, keys in sorted(record_keys().items())
        for key in sorted(keys)
        if not re.search(rf"(?<![A-Za-z0-9_]){re.escape(key)}(?:=|`)", page)
    ]
    assert absent == [], f"keys of the record lines that records.md does not name: {absent}"


API_PAGE = ROOT / "docs" / "internal" / "api.md"
# What a signature block shows around its declarations: the namespace and class it quotes them from.
SKELETON = re.compile(r"(?:namespace[\w:]+\{|(?:class|struct)\w+\{|public:|private:|protected:|\})")
# The statements of the page's usage examples: code a reader writes, not a declaration of a header.
EXAMPLE_STATEMENTS = ("Probeprobe{5}", "instance.")


def _without_comments(code: str) -> str:
    code = re.sub(r"/\*.*?\*/", " ", code, flags=re.S)
    code = re.sub(r"//[^\n]*", " ", code)
    return re.sub(r"(?m)^\s*#[^\n]*", " ", code)


def api_page_statements(page: str) -> list[str]:
    """Every statement of the page's `cpp` blocks, without comments, white space or the quoting skeleton."""
    out: list[str] = []
    for block in re.findall(r"^```cpp\n(.*?)^```", page, re.S | re.M):
        for statement in _without_comments(block).split(";"):
            text = re.sub(r"\s+", "", statement)
            while found := SKELETON.match(text):
                text = text[found.end() :]
            if len(text) >= 6:
                out.append(text)
    return out


def test_the_signatures_on_the_api_page_are_the_declarations_of_the_headers():
    """A signature the page shows is copied from a header, and must change when the header does.

    Every statement of a `cpp` block is found in a header, white space and comments aside, or is a listed example.
    """
    headers = "".join(
        re.sub(r"\s+", "", _without_comments(path.read_text())) for path in sorted((ROOT / "include").rglob("*.h"))
    )
    statements = api_page_statements(API_PAGE.read_text())
    assert len(statements) > 80, "the reader finds the page's blocks"
    stale = [s for s in statements if s not in headers and not s.startswith(EXAMPLE_STATEMENTS)]
    assert stale == [], f"statements of api.md's code blocks that no header declares: {stale}"
