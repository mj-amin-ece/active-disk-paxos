"""The baseline script and its table script.

The baseline script runs the primitives play under a `perf stat` wrapper at each power level on every backend. It
runs the register cells at three nodes under the same wrapper; `--dry-run` prints the invocations. The table script
renders the rows of the page from the result files and the stat outputs."""

import json
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parents[1]
ACTIONS = HERE / "actions.sh"
sys.path.insert(0, str(HERE))
import actions_table  # noqa: E402


def dry(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["bash", str(ACTIONS), "--dry-run", *args],
        capture_output=True,
        text=True,
        env={"PATH": "/usr/bin:/bin", "COMMPASS_CLOUDLAB_USER": "x"},
        check=False,
    )


def test_the_script_runs_the_primitives_at_every_power_level_and_the_register_cells_under_perf_stat(
    tmp_path: Path,
) -> None:
    r = dry("r320-cleanup-9", str(tmp_path))
    assert r.returncode == 0, r.stderr
    out = r.stdout
    for backend in ("udp", "afxdp", "rdma"):
        for power in ("high", "balanced", "low"):
            assert f'"backend": "{backend}", "ops": "10000", "power": "{power}"' in out, (backend, power)
            assert f"results_file={tmp_path}/primitives-{backend}-{power}.json" in out
    assert out.count("commpass/primitives.yaml") == 9
    assert (
        '"backend": "udp", "dsm_mode": "message", "node_count": "3", "writers": "1", "readers": "1", "ops": "20000"'
        in out
    )
    assert '"backend": "rdma", "dsm_mode": "onesided"' in out
    assert out.count("commpass/dsm.yaml") == 4, "the message plane on three backends, the one-sided plane on RDMA"
    assert "perf stat -e cycles,instructions,task-clock -o /tmp/commpass-run/stat.txt --" in out
    assert '"run_stat_out": "/tmp/commpass-run/stat.txt"' in out


def test_the_outdir_is_required_and_the_tier_named(tmp_path: Path) -> None:
    r = dry("r320-cleanup-9")
    assert r.returncode == 2 and "usage" in r.stderr


def test_the_table_has_the_pages_columns_and_the_runs_counters_in_rows_of_their_own(tmp_path: Path) -> None:
    """The counters belong to the run, not to one primitive.

    One `run` row per host and run carries them, for the initiator and for the responders. The primitive rows carry
    the latencies alone."""
    result = {
        "schema": 1,
        "run": {
            "started": "",
            "finished": "",
            "tier": "r320-cleanup-9",
            "play": "primitives.yaml",
            "variables": {"backend": "rdma", "ops": "10000", "power": "balanced"},
            "commit": "x",
            "dirty": False,
        },
        "nodes": [],
        "raw": {},
        "probes": {},
        "records": [
            {
                "host": "node1",
                "prefix": "PRIM-RESULT",
                "fields": {
                    "primitive": "ack",
                    "backend": "RDMA",
                    "power": "balanced",
                    "n": "10000",
                    "p50_us": "1.84",
                    "p99_us": "2.91",
                },
            },
            {
                "host": "node1",
                "prefix": "PRIM-RESULT",
                "fields": {
                    "primitive": "send",
                    "backend": "RDMA",
                    "power": "balanced",
                    "n": "10000",
                    "p50_us": "1.5",
                    "p99_us": "2.0",
                },
            },
            {"host": "node1", "prefix": "PRIM-SKIP", "fields": {"primitive": "ack_kernel", "reason": "no-offload"}},
            {"host": "node1", "prefix": "PRIM-DONE", "fields": {"primitives": "2"}},
        ],
    }
    (tmp_path / "primitives-rdma-balanced.json").write_text(json.dumps(result))
    stat = (
        "# started on Sat Nov  8 03:00:00 2026\n\n Performance counter stats for './build/release/examples/primitives':\n\n"
        "        12,000.50 msec task-clock                       #    0.600 CPUs utilized\n"
        "    36,000,000,000      cycles\n    18,000,000,000      instructions                     #    0.50  insn per cycle\n\n      20.001 seconds time elapsed\n"
    )
    for host in ("node1", "node2"):
        (tmp_path / f"primitives-rdma-balanced.{host}.stat.txt").write_text(stat)
    rows = actions_table.rows(tmp_path)
    assert rows[0] == {
        "backend": "RDMA",
        "primitive": "ack",
        "power": "balanced",
        "n": 10000,
        "p50_us": 1.84,
        "p99_us": 2.91,
        "cycles_per_op": None,
        "instructions_per_op": None,
        "cpu_share": None,
    }
    assert rows[1]["primitive"] == "send"
    # The run rows: the initiator's counters over every operation of the run (two primitives timed, 10 000 each),
    # the responder's row beside it.
    assert rows[2] == {
        "backend": "RDMA",
        "primitive": "run: initiator (node1)",
        "power": "balanced",
        "n": 20000,
        "p50_us": None,
        "p99_us": None,
        "cycles_per_op": 1800000.0,
        "instructions_per_op": 900000.0,
        "cpu_share": 0.6,
    }
    assert rows[3]["primitive"] == "run: responder (node2)" and rows[3]["cycles_per_op"] == 1800000.0
    table = actions_table.render(rows)
    assert (
        table.splitlines()[0]
        == "| backend | primitive | power | p50 (µs) | p99 (µs) | cycles / op | instructions / op | CPU share |"
    )
    assert "| RDMA | ack | balanced | 1.84 | 2.91 | — | — | — |" in table
    assert "| RDMA | run: initiator (node1) | balanced | — | — | 1.80e+06 | 9.00e+05 | 60 % |" in table


def test_the_register_rows_take_the_writers_and_the_readers_lines(tmp_path: Path) -> None:
    result = {
        "schema": 1,
        "run": {
            "started": "",
            "finished": "",
            "tier": "t",
            "play": "dsm.yaml",
            "variables": {"backend": "udp", "dsm_mode": "message", "ops": "20000"},
            "commit": "x",
            "dirty": False,
        },
        "nodes": [],
        "raw": {},
        "probes": {},
        "records": [
            {
                "host": "node1",
                "prefix": "DSM-RESULT",
                "fields": {
                    "role": "w",
                    "node": "node1",
                    "backend": "udp",
                    "mode": "message",
                    "ops": "20000",
                    "fast_reads": "0",
                    "thr_ops_s": "10000",
                    "p50_us": "90.1",
                    "p99_us": "140.2",
                    "p999_us": "200",
                },
            },
            {
                "host": "node2",
                "prefix": "DSM-RESULT",
                "fields": {
                    "role": "r",
                    "node": "node2",
                    "backend": "udp",
                    "mode": "message",
                    "ops": "20000",
                    "fast_reads": "19000",
                    "thr_ops_s": "20000",
                    "p50_us": "45.5",
                    "p99_us": "70.1",
                    "p999_us": "100",
                },
            },
        ],
    }
    (tmp_path / "registers-udp-message.json").write_text(json.dumps(result))
    for host, ms, cycles in (("node1", "4,000.00", "8,000,000,000"), ("node2", "2,000.00", "4,000,000,000")):
        (tmp_path / f"registers-udp-message.{host}.stat.txt").write_text(
            f"\n {ms} msec task-clock\n {cycles} cycles\n {cycles} instructions\n 10.000 seconds time elapsed\n"
        )
    rows = actions_table.rows(tmp_path)
    # a register node's counters are its whole life (it serves on after its line): the row says so by its power word
    assert [(r["primitive"], r["power"], r["p50_us"], r["cycles_per_op"], r["cpu_share"]) for r in rows] == [
        ("register write (message)", "auto, the node's life", 90.1, 400000.0, 0.4),
        ("register read (message)", "auto, the node's life", 45.5, 200000.0, 0.2),
    ]
