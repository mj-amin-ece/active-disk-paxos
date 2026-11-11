"""The primitives play (the baseline).

Three nodes run through the run role, every one in the background, and the initiator is waited for on its PRIM-DONE
line. The optional `perf stat` output of the role is fetched beside the result file (`run_stat_out`)."""

from pathlib import Path
from typing import Any, cast

import yaml

ROOT = Path(__file__).resolve().parents[2]
PLAY = ROOT / "ansible" / "commpass" / "primitives.yaml"
ROLE = ROOT / "ansible" / "roles" / "commpass_run"


def play() -> dict[str, Any]:
    return cast(dict[str, Any], yaml.safe_load(PLAY.read_text())[0])


def tasks() -> list[dict[str, Any]]:
    return cast(list[dict[str, Any]], play()["tasks"])


def test_the_play_runs_every_node_in_the_background_and_waits_for_the_initiators_done_line():
    v = play()["vars"]
    assert v["run_name"] == "primitives" and v["run_play"] == "primitives.yaml"
    assert v["ops"] == 10000 and v["power"] == "balanced" and v["backend"] == "auto"
    named = [t for t in tasks() if t["name"].startswith("Name this host's primitives command line")]
    assert len(named) == 2 and "prim_cmd" in named[0]["set_fact"], (
        "the command in its own task: a fact is not visible to the facts set beside it"
    )
    facts = named[1]["set_fact"]
    assert facts["run_background_cmds"] == "{{ [prim_cmd] }}"
    assert "'prefix': 'PRIM-DONE'" in str(facts["run_wait_for"]) and "inventory_hostname == initiator" in str(
        facts["run_wait_for"]
    )
    check = next(t for t in tasks() if t["name"].startswith("Assert the initiator printed its PRIM-DONE line"))
    assert "run_output.stdout" in str(check["assert"]["that"]) and "PRIM-DONE" in str(check["assert"]["that"])
    assert v["run_variables"]["power"] == "{{ power }}" and v["run_variables"]["ops"] == "{{ ops }}"


def test_the_role_fetches_a_perf_stat_output_beside_the_result_file():
    """`run_stat_out`: the file a `perf stat -o <file>` wrapper writes on each host, fetched as `<result>.<host>.stat.txt`."""
    d = cast(dict[str, Any], yaml.safe_load((ROLE / "defaults" / "main.yaml").read_text()))
    assert d["run_stat_out"] == ""
    reap = cast(list[dict[str, Any]], yaml.safe_load((ROLE / "tasks" / "reap.yaml").read_text()))
    names = [str(t.get("name", "")) for t in reap]
    assert names.index(next(n for n in names if n.startswith("Reap the"))) < names.index(
        next(n for n in names if "perf stat output to be written" in n)
    ), "perf stat writes at the program's exit: the fetch follows the reap"
    fetch = next(t for t in reap if "stat" in str(t.get("name", "")).lower() and "fetch" in t)
    assert "run_stat_out" in str(fetch["fetch"]["src"]) and ".stat.txt" in str(fetch["fetch"]["dest"])
    assert "run_stat_out | string | length > 0" in str(fetch["when"])
    assert "run_stat_out" in (ROLE / "README.md").read_text()
