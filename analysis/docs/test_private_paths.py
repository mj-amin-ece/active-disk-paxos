"""The published tree names nothing that only one machine has.

Three things are private by design: the directory of design documents that git ignores, a home directory, and a
personal archive of results. A tracked file that points at one of them points at nothing for a reader of the
repository. `.gitignore` names the ignored directory, as it must.
"""

from __future__ import annotations

import re
import subprocess
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
# A home directory is a person's. `ubuntu` and `runner` are the accounts of the distribution's image and of the
# workflow's runner, which the container of `just check-ubuntu` names.
PRIVATE = re.compile(
    r"docs/design|/home/(?!ubuntu/|runner/)[a-z][a-z0-9_-]*/|~/obsidian|\bobsidian\b|\bvault\b", re.IGNORECASE
)
# The rule itself, and the ignore rule: the two files that must name what they keep out.
ALLOWED = {"analysis/docs/test_private_paths.py", ".gitignore"}


def private_mentions(text: str) -> list[str]:
    """The lines of `text` that name a private place."""
    return [line.strip() for line in text.splitlines() if PRIVATE.search(line)]


def test_the_scan_finds_each_kind_of_private_place():
    assert private_mentions("see `docs/design/plan.md`") == ["see `docs/design/plan.md`"]
    assert private_mentions("results under ~/obsidian/usi/run") != []
    assert private_mentions("cp /home/someone/notes.md .") != []
    assert private_mentions("the vault's series") != []
    assert private_mentions("the paper's series, under /local/commpass and docs/internal/") == []
    assert private_mentions("the clone in the container, under /home/ubuntu/work") == []


def test_no_tracked_file_names_a_private_place():
    listed = subprocess.run(["git", "ls-files", "-z"], cwd=REPO, capture_output=True, check=True).stdout
    found = []
    for name in listed.decode().split("\0"):
        path = REPO / name
        if not name or name in ALLOWED or not path.is_file():
            continue
        try:
            text = path.read_text()
        except UnicodeDecodeError:
            continue  # a PDF, an image
        found += [f"{name}: {line[:100]}" for line in private_mentions(text)]
    assert found == [], "\n".join(found[:40])
