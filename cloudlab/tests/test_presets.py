"""The presets.

The developer's live under cloudlab/presets/, the paper's campaigns under cloudlab/presets/campaigns/ with the study
each served. The validator checks the branch against the remote, and `just presets` generates the presets page."""

from __future__ import annotations

import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PRESETS = ROOT / "cloudlab" / "presets"
CAMPAIGNS = PRESETS / "campaigns"
PAGE = ROOT / "docs" / "internal" / "getting-started" / "presets.md"
sys.path.insert(0, str(ROOT / "cloudlab"))
from tools import cli  # noqa: E402


def test_the_campaign_presets_say_what_they_served_and_the_developers_do_not():
    campaigns = sorted(CAMPAIGNS.glob("*.json"))
    assert len(campaigns) >= 10, "the paper's campaign presets live under presets/campaigns/"
    for path in campaigns:
        data = json.loads(path.read_text())
        assert data.get("served"), f"{path.name} names no campaign it served"
        assert data["$schema"] == "../../preset.schema.json", path.name
    for path in sorted(PRESETS.glob("*.json")):
        data = json.loads(path.read_text())
        assert "served" not in data, f"{path.name} is a developer's preset: no served field"
    assert len(campaigns) + len(list(PRESETS.glob("*.json"))) == 32


def test_validate_all_covers_both_directories(capsys):
    assert cli.main(["validate", "--all"]) == 0
    out = capsys.readouterr().out
    assert "presets/campaigns/sm-r320-9.json" in out and "presets/xl170-cleanup-9.json" in out


def test_a_branch_absent_from_the_remote_is_refused(tmp_path: Path, capsys, monkeypatch):
    """`validate --remote` asks the preset's repository for the branch or tag (git ls-remote); a local bare repository
    stands for the remote, so the test needs no network."""
    remote = tmp_path / "remote.git"
    work = tmp_path / "work"
    subprocess.run(["git", "init", "-q", "-b", "main", str(work)], check=True)
    (work / "f").write_text("x\n")
    subprocess.run(["git", "-C", str(work), "-c", "user.email=t@t", "-c", "user.name=t", "add", "f"], check=True)
    subprocess.run(
        ["git", "-C", str(work), "-c", "user.email=t@t", "-c", "user.name=t", "commit", "-q", "-m", "one"], check=True
    )
    subprocess.run(["git", "clone", "-q", "--bare", str(work), str(remote)], check=True)
    base = json.loads((PRESETS / "xl170-cleanup-9.json").read_text())
    base["$schema"] = "preset.schema.json"
    for branch, expected in (("main", 0), ("dev", 1)):
        base["params"]["commpass_repo"] = str(remote)
        base["params"]["commpass_branch"] = branch
        path = tmp_path / f"{branch}.json"
        path.write_text(json.dumps(base))
        assert cli.main(["validate", "--preset", str(path), "--remote"]) == expected, branch
        captured = capsys.readouterr()
        if expected:
            assert "dev" in captured.err and "not a branch or tag" in captured.err, captured.err
    # a repository that cannot be asked (no such path; a private one without credentials) is its own failure, not a missing branch
    base["params"]["commpass_repo"] = str(tmp_path / "nowhere.git")
    base["params"]["commpass_branch"] = "main"
    path = tmp_path / "nowhere.json"
    path.write_text(json.dumps(base))
    assert cli.main(["validate", "--preset", str(path), "--remote"]) == 1
    captured = capsys.readouterr()
    assert "could not ask" in captured.err and "not a branch or tag" not in captured.err, captured.err
    # COMMPASS_REMOTE stands in for every preset's repository (a by-hand run over SSH for a private one)
    monkeypatch.setenv("COMMPASS_REMOTE", str(remote))
    assert cli.main(["validate", "--preset", str(path), "--remote"]) == 0
    capsys.readouterr()


def test_the_presets_page_is_the_generators_output(capsys):
    assert PAGE.is_file(), "docs/internal/getting-started/presets.md does not exist: run `just presets`"
    assert cli.main(["presets"]) == 0
    generated = capsys.readouterr().out
    assert PAGE.read_text() == generated, "the page differs from `just presets`'s output: regenerate it"


def test_the_committed_preset_schema_is_the_generators_output(tmp_path: Path):
    """`just schema` writes `cloudlab/preset.schema.json`, and the committed file is that output, byte for byte.

    A change to the preset model shows as a diff here. The file ends with the newline the hooks ask for.
    """
    out = tmp_path / "preset.schema.json"
    assert cli.main(["schema", "--output", str(out)]) == 0
    assert out.read_text() == (ROOT / "cloudlab" / "preset.schema.json").read_text()
