"""The container of the workflow's environment (`tools/ci/`) is the workflow's: the same image, the same packages.

`just check-ubuntu` runs the check in it, so a change meets the runner's tools before a pull request does. That holds
only while the two files install the same things.
"""

from __future__ import annotations

import re
import subprocess
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
WORKFLOW = REPO / ".github" / "workflows" / "check.yml"
DOCKERFILE = REPO / "tools" / "ci" / "Dockerfile"


def apt_packages(text: str) -> set[str]:
    """The packages of the `apt-get install -y` commands of `text`, across continuation lines."""
    joined = text.replace("\\\n", " ")
    found: set[str] = set()
    for command in re.findall(r"apt-get install -y ([^\n&]+)", joined):
        found |= set(command.split())
    return found


def test_the_reader_finds_the_packages_of_a_continued_command():
    assert apt_packages("RUN apt-get update && apt-get install -y a b \\\n    c && rm -rf x\n") == {"a", "b", "c"}


def test_the_container_installs_the_workflows_packages():
    workflow = apt_packages(WORKFLOW.read_text())
    container = apt_packages(DOCKERFILE.read_text())
    assert workflow, "no apt-get install in the workflow"
    # The runner's image already has these three; a bare Ubuntu image does not.
    assert container - workflow == {"sudo", "git", "ca-certificates"}
    assert workflow - container == set()


def test_the_container_is_the_runners_release():
    runner = re.search(r"runs-on: ubuntu-(\d+\.\d+)", WORKFLOW.read_text()).group(1)
    assert f"FROM ubuntu:{runner}" in DOCKERFILE.read_text()


def test_the_container_installs_what_the_workflow_installs_by_pipx():
    workflow = set(re.findall(r"pipx install (\S+)", WORKFLOW.read_text()))
    container = set(re.findall(r"pipx install (\S+)", DOCKERFILE.read_text()))
    assert workflow == container == {"uv", "pre-commit"}


def test_the_recipe_runs_the_containers_script():
    shown = subprocess.run(["just", "--show", "check-ubuntu"], cwd=REPO, capture_output=True, text=True, check=False)
    assert shown.returncode == 0, shown.stderr
    assert "tools/ci/run.sh" in shown.stdout


def test_the_steps_are_the_recipes_lines_with_a_continued_line_joined():
    import sys

    sys.path.insert(0, str(REPO / "tools" / "ci"))
    import steps

    recipe = "# Run the check.\ncheck:\n    cmake --preset debug\n    python3 tool.py --report \\\n        utils mem\n    just tidy\n"
    assert steps.steps_of(recipe) == ["cmake --preset debug", "python3 tool.py --report utils mem", "just tidy"]
    shown = subprocess.run(["just", "--show", "check"], cwd=REPO, capture_output=True, text=True, check=True)
    found = steps.steps_of(shown.stdout)
    assert found[0].startswith("cmake --preset debug") and found[-1] == "just tidy" and len(found) > 15
