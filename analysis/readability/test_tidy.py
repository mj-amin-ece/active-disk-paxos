"""The lint's runner (`tidy.py`): which units it lints, and how the hook and the recipe reach it."""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).parent))
import tidy  # noqa: E402

ROOT = Path("/work/commpass")
DATABASE = [
    {"file": "/work/commpass/src/runtime/loop.cpp"},
    {"file": "/work/commpass/examples/vr.cpp"},
    {"file": "/work/commpass/tests/unit/runtime/loop_test.cpp"},
    {"file": "/work/commpass/build/debug/_deps/googletest-src/googletest/src/gtest-all.cc"},
    {"file": "/work/commpass/build/debug/generated/unit.cpp"},
    {"file": "/elsewhere/other.cpp"},
]


def test_the_units_are_the_databases_sources_of_the_tree():
    assert tidy.units_of(DATABASE, ROOT) == [
        "examples/vr.cpp",
        "src/runtime/loop.cpp",
        "tests/unit/runtime/loop_test.cpp",
    ]


def test_a_file_without_a_compile_command_is_skipped():
    """clang-tidy cannot lint what it cannot compile: a BPF program, a frozen copy, a fixture, the install consumer."""
    asked = [
        "src/runtime/loop.cpp",
        "src/xdp/dispatcher.c",
        "analysis/loc/programs/vr/c_vr.cpp",
        "tests/install/main.cpp",
    ]
    assert tidy.units_of(DATABASE, ROOT, asked) == ["src/runtime/loop.cpp"]


def test_every_unit_of_the_tree_is_under_a_directory_the_hook_names():
    """The hook's pattern selects the pushed sources; the runner then keeps those the database has."""
    config = (REPO / ".pre-commit-config.yaml").read_text()
    hook = config[config.index("- id: clang-tidy") :]
    hook = hook[: hook.index("\n      - id: ", 1)] if "\n      - id: " in hook[1:] else hook
    pattern = re.search(r"files: '([^']+)'", hook).group(1)
    for unit in (
        "src/runtime/loop.cpp",
        "examples/clean/c_vr.cpp",
        "tests/unit/runtime/loop_test.cpp",
        "src/xdp/probe.c",
    ):
        assert re.search(pattern, unit), unit
    assert not re.search(pattern, "analysis/loc/programs/vr/c_vr.cpp")


def test_the_hook_pins_the_lints_version():
    """The wheel brings the binary, so a developer's machine and the workflow give one verdict."""
    config = (REPO / ".pre-commit-config.yaml").read_text()
    hook = config[config.index("- id: clang-tidy") :]
    hook = hook[: hook.index("\n      - id: ", 1)] if "\n      - id: " in hook[1:] else hook
    assert "language: python" in hook
    assert re.search(r"additional_dependencies: \['clang-tidy==\d+\.\d+\.\d+'\]", hook), hook
    assert "entry: python analysis/readability/tidy.py" in hook
    assert "stages: [pre-push]" in hook


def test_the_tidy_recipe_runs_the_hook_over_every_file():
    shown = subprocess.run(["just", "--show", "tidy"], cwd=REPO, capture_output=True, text=True, check=False)
    assert shown.returncode == 0, shown.stderr
    assert "pre-commit run clang-tidy --hook-stage pre-push --all-files" in shown.stdout


def test_a_configuration_the_lint_does_not_know_ends_the_run(tmp_path: Path, capsys):
    """A plain run ignores an unknown option, so a stale name would stay in the file unseen. The runner asks first."""
    (tmp_path / "build" / "debug").mkdir(parents=True)
    (tmp_path / "build" / "debug" / "compile_commands.json").write_text("[]")
    (tmp_path / ".clang-tidy").write_text(
        "Checks: 'readability-*'\nCheckOptions:\n  - key: readability-magic-numbers.NoSuchOption\n    value: '1'\n"
    )
    assert tidy.main([], tmp_path) == 2
    assert "NoSuchOption" in capsys.readouterr().err

    (tmp_path / ".clang-tidy").write_text("Checks: 'readability-*'\n")
    assert tidy.main([], tmp_path) == 0


def test_every_enabled_check_is_an_error():
    text = (REPO / ".clang-tidy").read_text()
    assert re.search(r"^WarningsAsErrors: '\*'$", text, re.M)
    for nested in (REPO / "tests", REPO / "examples" / "protocols" / "tests", REPO / "examples" / "clean" / "tests"):
        config = (nested / ".clang-tidy").read_text()
        assert "InheritParentConfig: true" in config, nested
        assert "WarningsAsErrors" not in config, f"{nested}: the tests relax checks, never the errors"
    others = sorted(p for p in REPO.glob("**/.clang-tidy") if "build" not in p.parts)
    assert [str(p.relative_to(REPO)) for p in others] == [
        ".clang-tidy",
        "examples/clean/tests/.clang-tidy",
        "examples/protocols/tests/.clang-tidy",
        "tests/.clang-tidy",
    ]


def test_the_three_test_configs_are_one_text():
    texts = {
        (REPO / d / ".clang-tidy").read_text() for d in ("tests", "examples/protocols/tests", "examples/clean/tests")
    }
    assert len(texts) == 1


def test_a_push_runs_the_lint_and_nothing_that_takes_minutes():
    """git connects to the remote before it runs the push hooks, and the remote closes a connection that stays idle.

    So the push stage holds one hook, the lint of the pushed sources. The commit hooks ran at the commit and do not run
    again, and the gate is `just check`, which `just push` runs before it pushes.
    """
    import yaml

    config = yaml.safe_load((REPO / ".pre-commit-config.yaml").read_text())
    assert config["default_stages"] == ["pre-commit"]
    local = next(repo for repo in config["repos"] if repo["repo"] == "local")
    at_push = [hook["id"] for hook in local["hooks"] if "pre-push" in hook.get("stages", [])]
    assert at_push == ["clang-tidy"]
    assert not [hook["id"] for hook in local["hooks"] if hook["entry"].startswith("just check")]


def test_the_push_recipe_runs_the_gate_before_it_connects():
    shown = subprocess.run(["just", "--show", "push"], cwd=REPO, capture_output=True, text=True, check=False)
    assert shown.returncode == 0, shown.stderr
    gate, push = shown.stdout.find("just check"), shown.stdout.find("git push --no-verify")
    assert 0 <= gate < push, shown.stdout
