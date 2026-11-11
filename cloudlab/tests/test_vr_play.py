"""The kill of the VR play.

A replica is SIGKILLed `kill_after_s` seconds after its banner line. The play asserts the view-change line of a
surviving replica besides the clients' VR-RESULT: a load that ended before the kill proves nothing and fails loudly."""

from pathlib import Path
from typing import Any, cast

import yaml

ROOT = Path(__file__).resolve().parents[2]
VR = ROOT / "ansible" / "commpass" / "vr.yaml"


def play() -> dict[str, Any]:
    return cast(dict[str, Any], yaml.safe_load(VR.read_text())[0])


def tasks() -> list[dict[str, Any]]:
    return cast(list[dict[str, Any]], play()["tasks"])


def test_the_play_takes_the_kill_variables_and_records_them():
    v = play()["vars"]
    assert v["kill_node"] == "" and v["kill_after_s"] == 3
    assert (
        v["run_variables"]["kill_node"] == "{{ kill_node }}"
        and v["run_variables"]["kill_after_s"] == "{{ kill_after_s }}"
    )


def test_the_play_kills_the_named_replica_after_its_banner():
    """The killer is launched beside the replica (test_dsm_play.py says why). It kills the program by name at the
    write time of the banner line plus kill_after_s, and prints a KILL-AT record in its own log."""
    v = play()["vars"]
    assert v["run_log_dir"] == "/tmp/commpass-run"
    assert (
        "tools/kill_after_ready.py {{ run_log_dir }}/{{ run_name }}-0.log '{{ kill_host }}: backend ' {{ kill_after_s }} {{ run_name }}"
        in str(v["kill_cmd"])
    )
    resolve = next(t for t in tasks() if t["name"].startswith("Resolve the node to kill"))
    assert "vr_nodes[(kill_node | int) - 1]" in str(resolve["set_fact"]["kill_host"])
    guard = next(t for t in tasks() if t["name"].startswith("Assert the node to kill is a replica"))
    assert "kill_host in replica_nodes" in str(guard["assert"]["that"])
    name = next(t for t in tasks() if t["name"].startswith("Name this host's vr command line"))
    cmds = str(name["set_fact"]["run_background_cmds"])
    assert (
        "[vr_cmd]" in cmds and "[kill_cmd]" in cmds and "inventory_hostname == kill_host" in cmds and "{%" not in cmds
    )
    names = [t["name"] for t in tasks()]
    assert not any(n.startswith("Kill the chosen replica") for n in names)
    assert names.index(resolve["name"]) < names.index(name["name"]) and names.index(guard["name"]) < names.index(
        name["name"]
    )


def test_the_play_asserts_the_clients_primary_change_when_a_kill_is_set():
    """The view-change line of a surviving replica says a change happened, not that the load saw it. The client logs
    at WARNING when its primary changes, and the play asserts that line in the output of every client."""
    check = next(t for t in tasks() if t["name"].startswith("Assert every client saw the primary change"))
    assert check["when"] == 'kill_node != "" and inventory_hostname in client_nodes'
    # The library logs to stdout (logging.md): an assertion that searched stderr would fail every cell.
    assert "run_output.stdout" in str(check["assert"]["that"]) and "the primary changed" in str(check["assert"]["that"])
    assert check["assert"]["that"].count("'") % 2 == 0


def test_the_play_asserts_the_view_change_line_when_a_kill_is_set():
    read = next(t for t in tasks() if t["name"].startswith("Read the surviving replicas' view-change lines"))
    assert "vr: view change: view" in read["shell"] and "inventory_hostname != kill_host" in read["when"]
    check = next(t for t in tasks() if t["name"].startswith("Assert a surviving replica installed the next view"))
    assert check["when"] == 'kill_node != ""' and check.get("run_once") is True
    assert "difference([kill_host])" in str(check["assert"]["that"]) and "view change: view" in str(
        check["assert"]["that"]
    )
    names = [t["name"] for t in tasks()]
    assert names.index(check["name"]) < names.index("Reap the vr processes")


def test_the_play_runs_the_binary_it_is_given_and_vr_by_default():
    """The clean VR program (examples/clean/c_vr) prints the same VR-RESULT line and takes the same positional line.
    The play runs it through a `binary` relative to the examples directory, `vr` unless told otherwise, and the name
    the reap uses follows it."""
    v = play()["vars"]
    assert v["binary"] == "vr"
    assert "examples/{{ binary }}" in str(v["vr_cmd"])
    assert v["run_name"] == "{{ binary | basename }}"
    assert v["run_variables"]["binary"] == "{{ binary }}"
