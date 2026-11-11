"""The lint's configuration: what the tests relax, the suppressions' placement, the naming rules.

`test_tidy.py` holds the runner, the hook and the recipe.
"""

from __future__ import annotations

import re
import subprocess
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]


def test_the_tests_configs_relax_three_things_and_no_more():
    """A literal in an expectation is the test's content, and an `EXPECT_*` is a branch. A fixture's optional member
    is engaged in the set-up, where the optional check cannot follow it."""
    for config in (
        REPO / "tests" / ".clang-tidy",
        REPO / "examples" / "protocols" / "tests" / ".clang-tidy",
        REPO / "examples" / "clean" / "tests" / ".clang-tidy",
    ):
        text = config.read_text()
        checks = re.search(r"^Checks: '([^']*)'$", text, re.M).group(1).split(",")
        assert sorted(checks) == ["-bugprone-unchecked-optional-access", "-readability-magic-numbers"], config
        assert re.search(r"readability-function-cognitive-complexity\.IgnoreMacros\s*\n\s*value:\s*'?true'?", text), (
            config
        )


def test_no_nolint_comment_is_displaced_from_its_statement():
    """The formatter must not move a NOLINT comment away from the statement it silences.

    The formatter can wrap a long statement and leave a `// NOLINT(...)` trailer on its last line, where clang-tidy
    does not see it beside the diagnostic. It can also re-flow a `// NOLINTNEXTLINE(...)` comment onto two lines, so
    the next line is the continuation of the comment itself.
    """
    displaced = []
    for d in ("include", "src", "examples", "tests"):
        for path in sorted(p for p in (REPO / d).rglob("*") if p.suffix in (".h", ".cpp", ".c")):
            lines = path.read_text(errors="replace").split("\n")
            for i, line in enumerate(lines):
                code = line.split("//")[0]
                if "// NOLINT(" in line and code.count(")") > code.count("("):
                    displaced.append(
                        f"{path.relative_to(REPO)}:{i + 1}: a NOLINT trailer on a statement's continuation line"
                    )
                if "// NOLINTNEXTLINE(" in line and i + 1 < len(lines) and lines[i + 1].lstrip().startswith("//"):
                    displaced.append(f"{path.relative_to(REPO)}:{i + 1}: a NOLINTNEXTLINE whose next line is a comment")
    assert displaced == [], "\n".join(displaced)


def test_the_naming_exemptions_match_whole_identifiers(tmp_path: Path):
    """clang-tidy anchors an `IgnoredRegexp` at both ends of the value, so an alternation must be grouped.

    Unparenthesised, the anchors bind to its outer branches only, and a middle branch exempts any name that contains
    it. The test lints a scratch unit under a copy of the root config. A name that only contains an exempt word is
    flagged, a name the exemption is for is not.
    """
    # The naming options alone: a key a release of the lint added would stop an older one, and the options are the test.
    root = (REPO / ".clang-tidy").read_text()
    options = root[root.index("CheckOptions:") :]
    (tmp_path / ".clang-tidy").write_text("Checks: '-*,readability-identifier-naming'\n" + options)
    nested = tmp_path / "src"
    nested.mkdir()
    unit = nested / "probe.cpp"
    unit.write_text(
        "namespace commpass::utils {\n"
        "struct plain_box {};\n"  # Flagged under any exemption: the control.
        "struct is_thing {};\n"  # Exempt: the is_ prefix.
        "struct my_iterator_box {};\n"  # Flagged: contains iterator, is not iterator.
        "inline constexpr int other_bytes = 0;\n"  # Flagged under any exemption: the control.
        "inline constexpr int done_t = 1;\n"  # Exempt: the _t suffix.
        "inline constexpr int frame_size_bytes = 2;\n"  # Flagged: contains size, is not size.
        "}// namespace commpass::utils\n"
    )
    run = subprocess.run(
        ["clang-tidy", "--quiet", str(unit), "--", "-std=c++23"], capture_output=True, text=True, check=False
    )
    flagged = set(re.findall(r"invalid case style for \w+(?: \w+)? '(\w+)'", run.stdout + run.stderr))
    assert flagged == {"plain_box", "other_bytes", "my_iterator_box", "frame_size_bytes"}, (
        flagged,
        run.stdout[-800:],
        run.stderr[-400:],
    )


ENUMERATION = re.compile(r"\benum\s+(?:class\s+|struct\s+)?(\w+)\s*(?::\s*[\w:\s]+)?\{([^}]*)\}", re.S)
COMMENT = re.compile(r"//[^\n]*|/\*.*?\*/", re.S)


def enumerators_not_in_capitals(source: str) -> list[str]:
    """The `Enum::name` of every enumerator of `source` that is not UPPER_CASE."""
    found = []
    for enumeration in ENUMERATION.finditer(COMMENT.sub("", source)):
        for entry in enumeration.group(2).split(","):
            name = entry.split("=")[0].strip()
            if re.fullmatch(r"[A-Za-z_]\w*", name) and not re.fullmatch(r"[A-Z][A-Z0-9_]*", name):
                found.append(f"{enumeration.group(1)}::{name}")
    return found


def test_the_scan_finds_an_enumerator_in_another_case():
    source = "enum class Policy : std::uint8_t { HIGH_THROUGHPUT, Balanced, /* Old, */ lowPower = 3 };\nenum Flow { TCP_V4 };"
    assert enumerators_not_in_capitals(source) == ["Policy::Balanced", "Policy::lowPower"]


def test_the_root_config_gives_the_enumerators_one_case():
    text = (REPO / ".clang-tidy").read_text()
    for option in ("EnumConstantCase", "ScopedEnumConstantCase"):
        assert re.search(rf"readability-identifier-naming\.{option}\s*\n\s*value:\s*UPPER_CASE", text), option


def test_every_enumerator_of_the_tree_is_in_capitals():
    """The lint judges a unit and the headers its layer's filter names. This reads every enumeration at once."""
    listed = subprocess.run(
        ["git", "ls-files", "include", "src", "examples", "tests"], cwd=REPO, capture_output=True, text=True, check=True
    ).stdout.split()
    found = []
    for name in listed:
        if name.endswith((".h", ".cpp")) and "/golden/" not in name:
            found += [f"{name}: {hit}" for hit in enumerators_not_in_capitals((REPO / name).read_text())]
    assert not found, found


def test_an_option_only_the_builds_compiler_knows_is_not_a_finding(tmp_path: Path):
    """The compile database is g++'s, and one unit carries a warning option clang does not have
    (`-Wno-stringop-overflow`, for a false positive of g++ 13.3). The lint passes clang the option that keeps an
    unknown one quiet. The control shows the finding that option prevents."""
    import yaml

    root = yaml.safe_load((REPO / ".clang-tidy").read_text())
    extra = root.get("ExtraArgs")
    assert extra == ["-Wno-unknown-warning-option"], extra
    unit = tmp_path / "unit.cpp"
    unit.write_text("int answer() { return 42; }\n")
    # `-Werror` is the toolchain's: under it clang's warning about the option it does not know is an error.
    command = ["clang-tidy", "--quiet", str(unit), "--", "-std=c++23", "-Werror", "-Wno-a-warning-of-another-compiler"]

    # Any one check, added to the default set: the finding is a diagnostic of clang, which the default set shows.
    scratch = "Checks: 'misc-unused-using-decls'\nWarningsAsErrors: '*'\n"
    (tmp_path / ".clang-tidy").write_text(scratch)
    control = subprocess.run(command, capture_output=True, text=True, check=False)
    assert control.returncode != 0 and "unknown-warning-option" in control.stdout + control.stderr

    (tmp_path / ".clang-tidy").write_text(scratch + "ExtraArgs: " + str(extra) + "\n")
    quiet = subprocess.run(command, capture_output=True, text=True, check=False)
    assert quiet.returncode == 0, quiet.stdout + quiet.stderr
