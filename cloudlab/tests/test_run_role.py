"""The benchmark plays run through one role, commpass_run (launch, collect, reap, write).

Each run writes one result file."""

from __future__ import annotations

from pathlib import Path
from typing import Any, cast

import yaml

ROOT = Path(__file__).resolve().parents[2]
ANSIBLE = ROOT / "ansible"
ROLE = ANSIBLE / "roles" / "commpass_run"
PLAYS = ["vr.yaml", "dsm.yaml", "load.yaml", "ukharon.yaml", "ukharon_fp.yaml", "abd_ycsb.yaml"]


def load_yaml(path: Path) -> list[dict[str, Any]]:
    return cast(list[dict[str, Any]], yaml.safe_load(path.read_text()))


def load_play(name: str) -> list[dict[str, Any]]:
    return load_yaml(ANSIBLE / "commpass" / name)


def flatten_tasks(play: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """Every task of every play in the file, blocks (block/rescue/always) opened."""
    out: list[dict[str, Any]] = []

    def walk(tasks: list[dict[str, Any]]) -> None:
        for t in tasks:
            out.append(t)
            for k in ("block", "rescue", "always"):
                if k in t:
                    walk(t[k])

    for p in play:
        for k in ("pre_tasks", "tasks", "post_tasks"):
            walk(p.get(k, []))
    return out


def yaml_text(t: dict[str, Any]) -> str:
    return yaml.safe_dump(t)


def role_includes(tasks: list[dict[str, Any]]) -> set[str]:
    out: set[str] = set()
    for t in tasks:
        inc = t.get("include_role") or t.get("ansible.builtin.include_role")
        if inc and inc.get("name") == "commpass_run":
            out.add(str(inc.get("tasks_from", "main")))
    return out


def test_every_result_play_includes_the_role_and_launches_nothing_by_hand():
    for play in PLAYS:
        tasks = flatten_tasks(load_play(play))
        included = role_includes(tasks)
        assert {"launch", "collect", "reap", "write"} <= included, (play, included)
        hand = [
            t.get("name")
            for t in tasks
            if "setsid nohup" in yaml_text(t) or "to_nice_json" in yaml_text(t) or "pkill -x" in yaml_text(t)
        ]
        assert hand == [], (play, hand)


def test_the_role_has_its_four_entry_points_and_main_runs_them_in_order():
    assert sorted(p.stem for p in ROLE.glob("tasks/*.yaml")) == ["collect", "launch", "main", "reap", "write"]
    assert [t["include_tasks"] for t in load_yaml(ROLE / "tasks" / "main.yaml")] == [
        "launch.yaml",
        "collect.yaml",
        "reap.yaml",
        "write.yaml",
    ]


def test_collect_reads_an_absent_log_as_empty_output():
    text = (ROLE / "tasks" / "collect.yaml").read_text()
    assert "failed_when: false" in text
    assert (
        "stat" in text or "ignore_errors" in text or "2>/dev/null" in text
    )  # the slurp of a log that is not there is not a failure
    assert "run_output" in text


def test_the_write_step_creates_the_results_directory():
    text = (ROLE / "tasks" / "write.yaml").read_text()
    assert "file:" in text and "state: directory" in text and "run_results_path | dirname" in text
    assert (
        "results_file | realpath" in text
    )  # a relative path against the controller process's directory, as copy: dest: did


def _write_tasks() -> list[dict[str, Any]]:
    out: list[dict[str, Any]] = []
    for t in load_yaml(ROLE / "tasks" / "write.yaml"):
        out.append(t)
        for k in ("block", "rescue", "always"):
            out.extend(t.get(k, []))
    return out


def test_the_variables_travel_through_the_raw_file_not_the_command_line():
    text = (ROLE / "tasks" / "write.yaml").read_text()
    assert "--variables" in text and "to_json" in text and "run_variables" in text
    assemble = next(t for t in _write_tasks() if "results assemble" in str(t.get("name", "")))
    argv = (assemble.get("command") or assemble.get("ansible.builtin.command"))[
        "argv"
    ]  # argv, not a shell line: a quote in a path breaks nothing
    assert "results" in argv and "assemble" in argv
    assert not any(
        "{{ run_variables" in str(a) for a in argv
    )  # the variables go to a file, the file's path to the command
    assert any(".vars.tmp" in str(a) for a in argv)


def test_the_write_step_records_the_tree_and_the_build_that_ran():
    """`run.commit` is the controller checkout's: base_dir and build_preset say which tree and build ran on the nodes (the review)."""
    text = (ROLE / "tasks" / "write.yaml").read_text()
    assert "'base_dir': base_dir" in text and "'build_preset': build_preset" in text


def test_the_staged_files_are_removed_on_both_paths():
    block = next(t for t in load_yaml(ROLE / "tasks" / "write.yaml") if "block" in t)
    assert any("results assemble" in str(t.get("name", "")) for t in block["block"])
    assert any(str((t.get("file") or {}).get("state")) == "absent" for t in block["always"])


def test_the_before_probe_is_taken_at_collect_when_the_play_asks():
    """The CPU window of vr.yaml covers the clients' load only: it is taken after the replicas' launch and the
    discovery pause. A knob keeps it."""
    d = cast(dict[str, Any], yaml.safe_load((ROLE / "defaults" / "main.yaml").read_text()))
    assert d["run_probe_before"] == "launch"
    launch_probe = next(t for t in load_yaml(ROLE / "tasks" / "launch.yaml") if t.get("register") == "run_cpu_before")
    collect_probe = next(t for t in load_yaml(ROLE / "tasks" / "collect.yaml") if t.get("register") == "run_cpu_before")
    assert "run_probe_before == 'launch'" in str(launch_probe["when"]) and "run_probe_before == 'collect'" in str(
        collect_probe["when"]
    )
    assert load_play("vr.yaml")[0]["vars"]["run_probe_before"] == "collect"
    assert (
        "run_probe_before" not in load_play("ukharon.yaml")[0]["vars"]
    )  # its window was the whole run, before the launch


def test_a_hosts_background_programs_are_launched_from_one_script():
    """One script per host starts a host's processes milliseconds apart (abd_ycsb.yaml's header: the launch window), not one task each."""
    launch = next(
        t for t in load_yaml(ROLE / "tasks" / "launch.yaml") if "Launch the background" in str(t.get("name", ""))
    )
    assert "loop" not in launch
    script = str(launch.get("shell") or launch.get("ansible.builtin.shell"))
    assert "{% for" in script and "run_background_cmds" in script and "loop.index0" in script


def test_dsm_refuses_a_kill_target_that_is_an_active_node():
    tasks = flatten_tasks(load_play("dsm.yaml"))
    asserts = [t for t in tasks if "assert" in t and "kill_host not in active_nodes" in str(t["assert"])]
    assert asserts and "when" in asserts[0]


def test_the_role_defaults_name_every_variable_the_plays_set():
    d = cast(dict[str, Any], yaml.safe_load((ROLE / "defaults" / "main.yaml").read_text()))
    for k in (
        "run_background_cmds",
        "run_foreground_cmd",
        "run_timeout",
        "run_wait_s",
        "run_wait_for",
        "run_env",
        "run_pin_core",
        "run_rt_prio",
        "run_probes",
        "run_log_dir",
        "run_variables",
        "run_tier",
        "run_caps_dir",
        "results_file",
    ):
        assert k in d, k


def test_launch_leaves_the_log_paths_as_facts_for_the_play():
    """A role default (run_log_dir) is invisible to the play's tasks: the kill task and the fail messages read facts the role sets."""
    launch = load_yaml(ROLE / "tasks" / "launch.yaml")
    facts = [t for t in launch if "set_fact" in t]
    assert any("run_logs" in t["set_fact"] and "run_log_dir" in t["set_fact"] for t in facts), facts
    # A list is built by appending in a loop, one single-expression template per step. A template with text
    # around its expressions renders to a STRING, however much it looks like a list (ansible-core 2.19).
    # `run_logs[0]` on that string is "[", and a kill timed from the log of a replica waits its 60 s fallback.
    appends = [t for t in facts if "run_logs" in t["set_fact"] and "loop" in t]
    assert appends and "run_logs + [" in str(appends[0]["set_fact"]["run_logs"]), appends
    for t in facts:
        for v in t["set_fact"].values():
            assert "{%" not in str(v), v
    assert "run_logs" in (ROLE / "README.md").read_text()


def test_no_play_builds_a_list_from_a_templated_string():
    """`loop:` refuses a string, and a `[{% for %}...]` template is one (seen with the YCSB play on the VM)."""
    for play in PLAYS:
        for t in flatten_tasks(load_play(play)):
            facts = t.get("set_fact") or {}
            for k, v in facts.items():
                if k in ("run_background_cmds", "run_wait_for", "run_foreground_cmd"):
                    assert "{%" not in str(v), (play, k, v)


def test_the_reap_scope_is_the_hosts_unless_the_play_widens_it():
    d = cast(dict[str, Any], yaml.safe_load((ROLE / "defaults" / "main.yaml").read_text()))
    assert d["run_reap_scope"] == "hosts"
    kill = next(t for t in load_yaml(ROLE / "tasks" / "launch.yaml") if "stale" in str(t.get("name", "")))
    reap = next(t for t in load_yaml(ROLE / "tasks" / "reap.yaml") if "Reap" in str(t.get("name", "")))
    for t in (kill, reap):
        assert "run_reap_scope" in str(t["when"]) and "run_hosts" in str(t["when"]), t
    for play in ("dsm.yaml", "load.yaml"):
        assert load_play(play)[0]["vars"]["run_reap_scope"] == "all", play
    assert "run_reap_scope" not in load_play("vr.yaml")[0]["vars"]


def test_the_stale_kill_waits_for_the_processes_to_be_gone_before_the_launch():
    """A SIGTERM sent and not waited for races the launch: the new program finds the port bound and aborts."""
    kill = next(t for t in load_yaml(ROLE / "tasks" / "launch.yaml") if "stale" in str(t.get("name", "")))
    cmd = str(kill.get("shell") or kill.get("ansible.builtin.shell"))
    assert "pgrep -f '[/]examples/'" in cmd and "pkill -9 -f '[/]examples/'" in cmd and "sleep" in cmd, (
        cmd
    )  # every example: a leftover of another play holds the same port
