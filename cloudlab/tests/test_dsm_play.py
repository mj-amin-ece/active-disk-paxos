"""The register play ends on its result line.

The active nodes run in the background like the pure replicas. The role waits for the DSM-RESULT line of each one,
bounded by run_timeout, then the reap ends every process. A figures point or an A/B cell takes the seconds of the
load. It does not take the 600 s bound an active node would reach by serving on after its result."""

from pathlib import Path
from typing import Any, cast

import yaml

ROOT = Path(__file__).resolve().parents[2]
DSM = ROOT / "ansible" / "commpass" / "dsm.yaml"


def play() -> dict[str, Any]:
    return cast(dict[str, Any], yaml.safe_load(DSM.read_text())[0])


def tasks() -> list[dict[str, Any]]:
    return cast(list[dict[str, Any]], play()["tasks"])


def test_the_active_nodes_run_in_the_background_and_wait_for_their_result_line():
    name = next(t for t in tasks() if t["name"].startswith("Name this host's abd command line"))
    facts = name["set_fact"]
    assert str(facts["run_background_cmds"]).startswith("{{ [dsm_cmd]"), (
        "every node of the slice launches its abd in the background"
    )
    assert "run_foreground_cmd" not in facts or facts["run_foreground_cmd"] in ("", "''"), (
        "no node runs in the foreground any more"
    )
    assert "'prefix': 'DSM-RESULT'" in str(facts["run_wait_for"]) and "'count': 1" in str(facts["run_wait_for"])
    assert "inventory_hostname in active_nodes" in str(facts["run_wait_for"]) and "else {}" in str(
        facts["run_wait_for"]
    ), "the wait is the active nodes'"
    assert not any(str(t.get("set_fact", {}).get("run_foreground_cmd", "")).find("dsm_cmd") >= 0 for t in tasks())


def test_the_wait_is_bounded_by_the_plays_timeout_and_the_assertion_reads_the_logs():
    assert play()["vars"]["run_timeout"] == 600, "the bound on a stall stays the play's"
    collect = next(
        t for t in tasks() if "tasks_from" in t.get("include_role", {}) and t["include_role"]["tasks_from"] == "collect"
    )
    assert collect["name"].startswith("Wait for the active nodes' DSM-RESULT lines"), collect["name"]
    check = next(t for t in tasks() if t["name"].startswith("Assert every active node printed a DSM-RESULT line"))
    assert "run_output.stdout" in str(check["assert"]["that"]), (
        "the role folds the background logs into run_output.stdout"
    )
    assert "run_output.stderr" not in str(check["assert"]["fail_msg"]), (
        "a background run has no separate stderr: the message quotes the log's tail"
    )
    assert "run_output.stdout | split('\\n'))[-3:]" in str(check["assert"]["fail_msg"])


def test_the_play_runs_the_binary_it_is_given_and_abd_by_default():
    """The clean ABD program (examples/clean/c_abd) prints the same DSM-RESULT line: the play takes a `binary`
    relative to the examples directory, `abd` unless told otherwise."""
    v = play()["vars"]
    assert v["binary"] == "abd"
    assert "examples/{{ binary }}" in str(v["dsm_cmd"])
    assert v["run_name"] == "{{ binary | basename }}", (
        "the reap's pkill -x and the logs' name follow the binary (clean/c_abd is reaped as c_abd)"
    )
    assert v["run_variables"]["binary"] == "{{ binary }}"


def test_the_killer_is_launched_beside_the_replica_by_the_roles_launch():
    """The killer is a second background command on the kill host, launched with the replica by the role's one launch
    script. It is `tools/kill_after_ready.py`: it kills the program by name at the ready line's write time plus
    kill_after_s. It prints a KILL-AT record in its own log beside the replica's. The play names the replica's log,
    so it sets the role's log directory itself, and no kill task remains.

    A kill task of the play would count its delay from the moment ansible reached it. With every node launched
    before that task, the kill would fall after a fast load: the RDMA reader's million ops are over in six seconds.
    The replica would die after the readers had printed their result, and nobody would mark it. The timing record
    of such a task read 2.3 s late on a passing run."""
    v = play()["vars"]
    assert v["run_log_dir"] == "/tmp/commpass-run", "the play names the replica's log before the role runs"
    assert (
        "tools/kill_after_ready.py {{ run_log_dir }}/{{ run_name }}-0.log 'DSM-READY ' {{ kill_after_s }} {{ run_name }}"
        in str(v["kill_cmd"])
    )
    name = next(t for t in tasks() if t["name"].startswith("Name this host's abd command line"))
    cmds = str(name["set_fact"]["run_background_cmds"])
    assert (
        "[dsm_cmd]" in cmds and "[kill_cmd]" in cmds and "inventory_hostname == kill_host" in cmds and "{%" not in cmds
    )
    names = [t["name"] for t in tasks()]
    assert not any(n.startswith("Kill the chosen replica") for n in names), (
        "no kill task: the killer is the kill host's second command"
    )
    assert names.index(next(n for n in names if n.startswith("Resolve the node to kill"))) < names.index(
        name["name"]
    ), "the kill host is known when the commands are named"
    assert names.index(next(n for n in names if n.startswith("Assert the node to kill"))) < names.index(name["name"])


def test_the_assertions_messages_list_the_peers_lines_with_regex_findall():
    """`split('\\n') | select('match', …)` inside the block scalar of a message renders `[]` under Ansible's
    templating, though the assertion's own expression works. `regex_findall(…, multiline=True)` renders the lines, so
    a failure says what the node printed."""
    check = next(
        t for t in tasks() if t["name"].startswith("Assert every active node marked the killed replica unreachable")
    )
    assert "regex_findall" in str(check["assert"]["fail_msg"]) and "select('match'" not in str(
        check["assert"]["fail_msg"]
    )


def test_the_plays_vars_name_every_key_once():
    """A duplicate key in a play's vars is taken silently (the last one wins under PyYAML, a warning under ansible):
    no play names a key twice."""
    import re

    for name in ("dsm.yaml", "vr.yaml", "abd_ycsb.yaml", "rdma.yaml"):
        text = (ROOT / "ansible" / "commpass" / name).read_text()
        block = text.split("\n  vars:\n", 1)[1].split("\n  tasks:\n", 1)[0]
        keys = re.findall(r"^    ([a-z_]+):", block, re.M)
        assert len(keys) == len(set(keys)), (
            f"{name}: duplicate vars {sorted(k for k in set(keys) if keys.count(k) > 1)}"
        )
