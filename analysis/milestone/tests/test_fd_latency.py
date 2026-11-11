"""The detectors' detection latency from a run's result file: the A/B metric of the kernel twins.

It is the first FD-SUSPECT of the victim on any host after the victim's FD-DEATH-PLANNED, in milliseconds."""

import json
import subprocess
import sys
from pathlib import Path

FD_LATENCY = Path(__file__).resolve().parents[1] / "fd_latency.py"


def run(path: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run([sys.executable, str(FD_LATENCY), str(path)], capture_output=True, text=True, check=False)


def test_the_latency_is_the_first_suspicion_of_the_victim_after_its_planned_death(tmp_path: Path) -> None:
    f = tmp_path / "r.json"
    f.write_text(
        json.dumps(
            {
                "records": [
                    {
                        "host": "node3",
                        "prefix": "FD-DEATH-PLANNED",
                        "fields": {"t_real_ns": "1000000000", "t_steady_ns": "5"},
                    },
                    # Before the death: a false suspicion, not the detection.
                    {
                        "host": "node1",
                        "prefix": "FD-SUSPECT",
                        "fields": {"pred": "2", "name": "node3", "t_real_ns": "900000000", "t_steady_ns": "1"},
                    },
                    # Another node suspected: not the victim.
                    {
                        "host": "node2",
                        "prefix": "FD-SUSPECT",
                        "fields": {"pred": "0", "name": "node1", "t_real_ns": "1200000000", "t_steady_ns": "9"},
                    },
                    {
                        "host": "node1",
                        "prefix": "FD-SUSPECT",
                        "fields": {"pred": "2", "name": "node3", "t_real_ns": "1350000000", "t_steady_ns": "9"},
                    },
                    {
                        "host": "node1",
                        "prefix": "FD-SUSPECT",
                        "fields": {"pred": "2", "name": "node3", "t_real_ns": "1600000000", "t_steady_ns": "9"},
                    },
                ]
            }
        )
    )
    r = run(f)
    assert r.returncode == 0 and r.stdout.strip() == "detect_ms=350.0", r.stderr


def test_a_run_without_a_death_or_a_suspicion_gives_no_number(tmp_path: Path) -> None:
    f = tmp_path / "r.json"
    f.write_text(
        json.dumps(
            {"records": [{"host": "node3", "prefix": "FD-DEATH-PLANNED", "fields": {"t_real_ns": "1000000000"}}]}
        )
    )
    r = run(f)
    assert r.returncode == 2 and r.stdout == "" and "no FD-SUSPECT of node3" in r.stderr
    f.write_text(
        json.dumps(
            {"records": [{"host": "node1", "prefix": "FD-SUSPECT", "fields": {"name": "node3", "t_real_ns": "1"}}]}
        )
    )
    r = run(f)
    assert r.returncode == 2 and "no FD-DEATH-PLANNED" in r.stderr
