"""The one play recipe under the public ones.

Every recipe that runs a play of ansible/commpass/ goes through `_play`. It resolves the inventory of a preset (the
two of the Vagrant cluster for `vm`) and passes the extra words through as given."""

from __future__ import annotations

import os
import re
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
JUSTFILE = ROOT / "justfile"


def recipes() -> dict[str, str]:
    """Every recipe's text (its header, dependencies included, and its indented lines), by name."""
    found: dict[str, list[str]] = {}
    current: str | None = None
    for line in JUSTFILE.read_text().splitlines():
        if (
            line
            and not line[0].isspace()
            and not line.startswith("#")
            and ":" in line
            and not line.startswith(("set ", "export "))
            and ":=" not in line
        ):
            current = line.split(":", 1)[0].split()[0]
            found[current] = [line]
        elif current is not None and line.startswith((" ", "\t")):
            found[current].append(line)
    return {name: "\n".join(body) for name, body in found.items()}


def test_every_play_recipe_goes_through_the_private_play_recipe():
    """A recipe that names a play of ansible/commpass/ calls `just _play`; `_play` is the one recipe that runs
    ansible-playbook for those plays (the Electrode recipes run their own, older ansible)."""
    bodies = recipes()
    assert "_play" in bodies, "no _play recipe"
    runners = [name for name, body in bodies.items() if "ansible-playbook" in body and not name.startswith("electrode")]
    assert runners == ["_play"], runners
    for name, text in bodies.items():
        if name == "_play" or name.startswith("electrode"):
            continue
        if re.search(r"\b[a-z_]+\.yaml\b", text):
            # a recipe that names a play: through `_play` as a dependency, or through `just vm-play` (itself over _play)
            assert "(_play " in text or "just vm-play" in text, name


def test_the_vm_preset_names_its_two_inventories_and_passes_extra_vars_through():
    """`just _play vm <play> "<extra>"` runs the play against the Vagrant inventory and ansible/inventories/vm.yaml with
    the extra words verbatim (a JSON extra var keeps its quotes); a tier's preset runs against its own inventory. The
    dry run prints the recipe's script with the parameters substituted, so the pins are on the substituted lines."""
    extra = '-e build_preset=asan -e \'{"ctest_args": "-R Loop"}\''
    shown = subprocess.run(
        ["just", "--dry-run", "_play", "vm", "unit_tests.yaml", extra],
        cwd=ROOT,
        capture_output=True,
        text=True,
        check=False,
    )
    out = shown.stdout + shown.stderr
    assert shown.returncode == 0, out
    assert '[ "vm" = "vm" ]' in out, out
    assert (
        'inventory="-i ../vm/.vagrant/provisioners/ansible/inventory/vagrant_ansible_inventory -i inventories/vm.yaml"'
        in out
    ), out
    assert "commpass/unit_tests.yaml " + extra in out, out
    tier = subprocess.run(
        ["just", "--dry-run", "_play", "xl170-cleanup-9", "deploy.yaml"],
        cwd=ROOT,
        capture_output=True,
        text=True,
        check=False,
    )
    out = tier.stdout + tier.stderr
    assert tier.returncode == 0, out
    assert (
        '[ "xl170-cleanup-9" = "vm" ]' in out
        and 'inventory="-i inventories/xl170-cleanup-9.yaml"' in out
        and "commpass/deploy.yaml" in out
    ), out


def test_a_json_extra_var_reaches_ansible_through_a_public_recipe():
    """The flag set of `ukharon` and the filter of `vm-test` travel as JSON extra vars. Seen from a user's command,
    they keep their quotes all the way to the ansible line."""
    shown = subprocess.run(
        ["just", "--dry-run", "ukharon", "vm"], cwd=ROOT, capture_output=True, text=True, check=False
    )
    out = shown.stdout + shown.stderr
    assert shown.returncode == 0, out
    assert '-e \'{"fd_flags": "--topology ring --plane send --detect freeze --sender threads"}\'' in out, out
    shown = subprocess.run(
        ["just", "--dry-run", "vm-test", "Loop.*"], cwd=ROOT, capture_output=True, text=True, check=False
    )
    out = shown.stdout + shown.stderr
    assert shown.returncode == 0, out
    assert '-e \'{"ctest_args": "-R Loop.*"}\'' in out, out


def test_the_public_recipes_keep_their_names_and_positionals():
    """The frozen forms: the names and positional parameters of the recipes are the ones the paper's campaigns ran
    with. A recipe may gain a trailing `extra` only."""
    text = JUSTFILE.read_text()
    for header in (
        'vr preset backend="udp" requests="100000" load="1" retransmit="10" f="1" results="" pin="" clients="1" flags=""',
        'ukharon preset backend="udp" hb="100" check="250" duration="10" kill_node="" kill_after="3" results="" pin="" flags="--topology ring --plane send --detect freeze --sender threads" isolation=""',
        'ukharon-fp preset backend="udp" hb_us="50" x_us="1000" run_s="20" flags="--topology ring --plane send --detect freeze --probe" isolation="none" results=""',
        'dsm preset backend="udp" mode="auto" writers="1" readers="1" ops="10000" ipoib="false" results="" timeout="320" nodes="0"',
        'abd-ycsb preset binary="abd_ycsb" backend="udp" mode="auto" get_pct="95" registers="64" dist="zipf" ops="10000" warmup="0" payload="2" servers="3" client_procs="4" port_base="13300" ipoib="false" results="" results_dir="" timeout="320" nodes="0"',
        'load preset backend="udp" mode="message" op="read" target="one" clients="1" ops="10000" ipoib="false" results="" timeout="320" nodes="0"',
        'pingpong preset iterations="10000"',
        'tune preset state="tuned"',
        'vm-play playbook extra=""',
        'vm-test filter=""',
    ):
        assert re.search("^" + re.escape(header) + r'( extra="")?:( .*)?$', text, re.M), header


def test_a_local_justfile_is_read_when_present_and_ignored_by_git():
    """A developer's own recipes live in `local.just`: the justfile imports it when it exists, and git ignores it."""
    text = (ROOT / "justfile").read_text()
    assert re.search(r"^import\? 'local\.just'$", text, re.M)
    ignored = (ROOT / ".gitignore").read_text().splitlines()
    assert "/local.just" in ignored


def test_a_tiers_matrix_file_goes_under_an_ignored_directory_unless_told_otherwise():
    """`just matrix` writes a tier's file under `.matrix/baselines/`, which git ignores, so a run leaves the tree
    clean. `COMMPASS_BASELINES` names another directory, relative to the root, and `just compare` reads the same."""

    def baselines(environment: dict[str, str]) -> str:
        shown = subprocess.run(
            ["just", "--evaluate", "baselines"],
            cwd=ROOT,
            capture_output=True,
            text=True,
            check=True,
            env={**os.environ, **environment},
        )
        return shown.stdout.strip()

    clean = {key: value for key, value in os.environ.items() if key != "COMMPASS_BASELINES"}
    default = subprocess.run(
        ["just", "--evaluate", "baselines"], cwd=ROOT, capture_output=True, text=True, check=True, env=clean
    )
    assert default.stdout.strip() == ".matrix/baselines"
    assert ".matrix/" in (ROOT / ".gitignore").read_text().splitlines()
    assert baselines({"COMMPASS_BASELINES": "elsewhere/pages"}) == "elsewhere/pages"
    bodies = recipes()
    for name in ("vm-matrix", "matrix", "compare"):
        assert "{{baselines}}/" in bodies[name], name


def test_the_figures_recipe_keeps_the_detector_states_apart():
    """`just figures <tier> fd <workspace> tuned` after the stock sweep must not find every point "done already" in
    the same directory: the output directory of the detectors carries the state."""
    body = recipes()["figures"]
    assert 'fd-" + state' in body or "fd-{{state}}" in body or "/fd-" in body
