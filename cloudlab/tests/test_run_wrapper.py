"""The `run_wrapper` of the run role.

It is a command prefix placed between the pinning and the program on both command lines (the background launch, the
foreground run), empty by default. A profile is `perf record … --` in front of the program and nothing else changes."""

from __future__ import annotations

from pathlib import Path
from typing import Any, cast

import jinja2
import yaml

ROOT = Path(__file__).resolve().parents[2]
ROLE = ROOT / "ansible" / "roles" / "commpass_run"
WRAPPER = "perf record -g -F 4000 -o /tmp/commpass-run/perf.data --"


def task(file: str, name_prefix: str) -> dict[str, Any]:
    tasks = cast(list[dict[str, Any]], yaml.safe_load((ROLE / "tasks" / file).read_text()))
    return next(t for t in tasks if str(t.get("name", "")).startswith(name_prefix))


def render(template: str, **variables: Any) -> str:
    return jinja2.Template(template).render(**variables)


def test_the_wrapper_sits_between_the_pinning_and_the_program_on_the_background_launch() -> None:
    shell = task("launch.yaml", "Launch the background")["shell"]
    line = render(
        shell,
        base_dir="/local/commpass",
        run_log_dir="/tmp/commpass-run",
        run_name="abd",
        run_env="",
        run_rt_prio="",
        run_pin_core="3",
        run_wrapper=WRAPPER,
        run_background_cmds=["./build/release/examples/abd a b"],
    )
    assert "taskset -c 3 " + WRAPPER + " ./build/release/examples/abd a b" in line, line
    plain = render(
        shell,
        base_dir="/local/commpass",
        run_log_dir="/tmp/commpass-run",
        run_name="abd",
        run_env="",
        run_rt_prio="",
        run_pin_core="3",
        run_wrapper="",
        run_background_cmds=["./build/release/examples/abd a b"],
    )
    assert "taskset -c 3 ./build/release/examples/abd a b" in plain, plain
    assert "perf" not in plain


def test_the_wrapper_sits_between_the_pinning_and_the_program_on_the_foreground_run() -> None:
    cmd = task("collect.yaml", "Run the foreground")["shell"]["cmd"]
    line = " ".join(
        render(
            cmd,
            run_timeout=90,
            run_env="",
            run_rt_prio="",
            run_pin_core="3",
            run_wrapper=WRAPPER,
            run_foreground_cmd="./build/release/examples/abd a b",
        ).split()
    )
    assert line.endswith("taskset -c 3 " + WRAPPER + " ./build/release/examples/abd a b"), line
    plain = " ".join(
        render(
            cmd,
            run_timeout=90,
            run_env="",
            run_rt_prio="",
            run_pin_core="",
            run_wrapper="",
            run_foreground_cmd="./build/release/examples/abd a b",
        ).split()
    )
    assert plain == "timeout 90 stdbuf -oL -eL ./build/release/examples/abd a b", plain


def test_the_wrapper_and_the_profile_path_are_role_inputs_with_empty_defaults() -> None:
    defaults = cast(dict[str, Any], yaml.safe_load((ROLE / "defaults" / "main.yaml").read_text()))
    assert defaults["run_wrapper"] == "" and defaults["run_perf_out"] == ""
    readme = (ROLE / "README.md").read_text()
    assert "`run_wrapper`" in readme and "`run_perf_out`" in readme


def test_the_collect_step_reports_the_profile_twice_and_fetches_both() -> None:
    text = (ROLE / "tasks" / "collect.yaml").read_text()
    assert "--no-children" in text and "--children -g none" in text, (
        "the self time with its callers, and the inclusive time"
    )
    assert "perf-children" in text, "both reports fetched beside the result file"
