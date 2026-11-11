"""The result file (schema 1) and the `results` CLI."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from tools import cli, results

REPO = Path(__file__).resolve().parents[2]
T0 = "2026-10-19T10:00:00Z"
T1 = "2026-10-19T10:01:00Z"


def _raw(lines_by_host: dict[str, str]) -> dict[str, results.HostOutput]:
    return {h: results.HostOutput(stdout=text, stderr="", rc=None) for h, text in lines_by_host.items()}


def result_with(records: list[str]) -> results.Result:
    """A Result whose raw holds the given `host PREFIX k=v …` lines, one per record."""
    by_host: dict[str, str] = {}
    for line in records:
        host, rest = line.split(" ", 1)
        by_host[host] = by_host.get(host, "") + rest + "\n"
    return results.assemble(
        _raw(by_host), tier="vm", play="vr.yaml", variables={}, started=T0, finished=T1, caps_dir=None, repo=REPO
    )


def write_result(tmp_path: Path, records: list[str]) -> Path:
    p = tmp_path / "r.json"
    p.write_text(result_with(records).model_dump_json(by_alias=True, indent=2))
    return p


def test_assemble_writes_schema_one_with_the_run_the_nodes_the_records_and_the_raw(tmp_path: Path):
    raw = {
        "node4": results.HostOutput(
            stdout="node4: protocol UDP\nVR-RESULT variant=udp f=1 throughput_ops=8187.6 p50_us=119.9 p99_us=149.3\n",
            stderr="",
            rc=0,
        ),
        "node1": results.HostOutput(stdout="node1: protocol UDP\n", stderr="", rc=None),
    }
    caps = tmp_path / "caps"
    caps.mkdir()
    (caps / "node1.json").write_text(
        json.dumps(
            {
                "name": "node1",
                "iface": "eth1",
                "rdma_devices": ["rxe0"],
                "driver": "virtio_net",
                "kernel": "6.8",
                "rx_queues": 1,
                "tune_state": "default",
                "ipoib": False,
                "tuning": {"mtu": "1500"},
            }
        )
    )
    r = results.assemble(
        raw,
        tier="vm",
        play="vr.yaml",
        variables={"backend": "udp", "f": "1"},
        started=T0,
        finished=T1,
        caps_dir=caps,
        repo=REPO,
    )
    assert (
        r.schema_version == 1
        and r.run.tier == "vm"
        and r.run.play == "vr.yaml"
        and r.run.variables == {"backend": "udp", "f": "1"}
    )
    assert r.run.started == T0 and r.run.finished == T1
    assert r.run.commit.startswith("paper-2026-09") and isinstance(r.run.dirty, bool)
    assert [n.name for n in r.nodes] == ["node1"] and r.nodes[0].rx_queues == 1 and r.nodes[0].tuning == {"mtu": "1500"}
    assert [(x.host, x.prefix, x.fields["p50_us"]) for x in r.records] == [("node4", "VR-RESULT", "119.9")]
    assert set(r.raw) == {"node1", "node4"} and r.raw["node1"].rc is None and r.raw["node4"].rc == 0
    text = r.model_dump_json(by_alias=True, indent=2)
    assert json.loads(text)["schema"] == 1
    p = tmp_path / "r.json"
    p.write_text(text)
    assert results.load(p).run.commit == r.run.commit


def test_assemble_keeps_a_host_with_no_output_and_no_record():
    r = results.assemble(
        {"node2": results.HostOutput(stdout="", stderr="", rc=None)},
        tier="vm",
        play="ukharon.yaml",
        variables={},
        started=T0,
        finished=T1,
        caps_dir=None,
        repo=REPO,
    )
    assert r.raw["node2"].stdout == "" and r.records == [] and r.nodes == []


def test_summarize_tables_every_family_present_with_the_union_of_its_keys():
    r = result_with(
        [
            "node4 VR-RESULT variant=udp throughput_ops=1 p50_us=2",
            "node5 VR-RESULT variant=udp throughput_ops=3 p50_us=4 p99_us=5",
            "node1 FD-FP-SUMMARY variant=x fp=0",
        ]
    )
    t = results.summarize(r)
    assert set(t) == {"VR-RESULT", "FD-FP-SUMMARY"}
    assert t["VR-RESULT"][0] == ["host", "variant", "throughput_ops", "p50_us", "p99_us"]
    assert t["VR-RESULT"][1] == ["node4", "udp", "1", "2", ""]
    assert t["VR-RESULT"][2] == ["node5", "udp", "3", "4", "5"]
    assert results.render_csv(t["VR-RESULT"]).splitlines()[0] == "host,variant,throughput_ops,p50_us,p99_us"
    assert results.summarize(r, family="FD-FP-SUMMARY") == {
        "FD-FP-SUMMARY": [["host", "variant", "fp"], ["node1", "x", "0"]]
    }


def test_summarize_names_an_absent_family_and_exits_zero(tmp_path: Path, capsys):
    p = write_result(tmp_path, ["node4 VR-RESULT variant=udp"])
    assert cli.main(["results", "summarize", str(p), "--family", "DSM-RESULT"]) == 0
    assert capsys.readouterr().out.strip() == f"no DSM-RESULT records in {p}"


def test_load_refuses_a_file_without_the_schema_field(tmp_path: Path, capsys):
    p = tmp_path / "old.json"
    p.write_text(json.dumps({"logs": {"node1": "a"}}))
    with pytest.raises(ValueError, match="no 'schema' field"):
        results.load(p)
    assert cli.main(["results", "validate", str(p)]) == 2
    assert "no 'schema' field" in capsys.readouterr().out


def test_load_refuses_another_schema_version(tmp_path: Path):
    p = tmp_path / "r.json"
    d = json.loads(result_with(["node4 VR-RESULT variant=udp"]).model_dump_json(by_alias=True))
    d["schema"] = 2
    p.write_text(json.dumps(d))
    with pytest.raises(ValueError, match="result schema 2 is not 1"):
        results.load(p)


def test_the_committed_schema_is_the_generated_one():
    assert (REPO / "cloudlab" / "results" / "schema.json").read_text() == results.schema_json()


def test_validate_and_assemble_through_the_cli(tmp_path: Path, capsys):
    raw = tmp_path / "raw.json"
    raw.write_text(
        json.dumps(
            {
                "node4": {
                    "stdout": "VR-RESULT variant=udp f=1 throughput_ops=1 p50_us=2 p99_us=3\n",
                    "stderr": "",
                    "rc": 0,
                }
            }
        )
    )
    vars_ = tmp_path / "vars.json"
    vars_.write_text(json.dumps({"backend": "udp", "vr_flags": "--log --execute-replicas"}))
    probes = tmp_path / "probes.json"
    probes.write_text(json.dumps({"node4": {"cpu_before": "cpu 1 2 3", "cpu_after": "cpu 4 5 6", "ntp": "yes"}}))
    out = tmp_path / "results" / "vr.json"
    assert (
        cli.main(
            [
                "results",
                "assemble",
                "--raw",
                str(raw),
                "--out",
                str(out),
                "--tier",
                "vm",
                "--play",
                "vr.yaml",
                "--variables",
                str(vars_),
                "--probes",
                str(probes),
                "--started",
                T0,
                "--finished",
                T1,
                "--repo",
                str(REPO),
            ]
        )
        == 0
    )
    assert capsys.readouterr().out.strip() == f"wrote {out}: 1 records from 1 hosts"
    r = results.load(out)
    assert r.run.variables["vr_flags"] == "--log --execute-replicas" and r.probes["node4"].cpu_after == "cpu 4 5 6"
    assert cli.main(["results", "validate", str(out)]) == 0
    assert capsys.readouterr().out.startswith("valid: schema 1, 1 records, 1 hosts, 0 nodes")
    assert cli.main(["results", "summarize", str(out), "--csv"]) == 0
    assert "host,variant,f,throughput_ops,p50_us,p99_us" in capsys.readouterr().out


def test_a_boolean_variable_is_recorded_as_true_or_false(tmp_path: Path, capsys):
    """The variables are strings, verbatim: a YAML bool must not become 'False' beside the 'true' of the matrix."""
    r = results.assemble(
        {},
        tier="vm",
        play="dsm.yaml",
        variables={"use_ipoib": False, "kill": True, "nothing": None, "ops": 3, "name": "x"},
        started=T0,
        finished=T1,
        caps_dir=None,
        repo=REPO,
    )
    assert r.run.variables == {"use_ipoib": "false", "kill": "true", "nothing": "", "ops": "3", "name": "x"}
    raw = tmp_path / "raw.json"
    raw.write_text("{}")
    vars_ = tmp_path / "vars.json"
    vars_.write_text(json.dumps({"use_ipoib": False}))
    out = tmp_path / "r.json"
    assert (
        cli.main(
            [
                "results",
                "assemble",
                "--raw",
                str(raw),
                "--out",
                str(out),
                "--tier",
                "vm",
                "--play",
                "dsm.yaml",
                "--variables",
                str(vars_),
                "--started",
                T0,
                "--finished",
                T1,
                "--repo",
                str(REPO),
            ]
        )
        == 0
    )
    assert results.load(out).run.variables == {"use_ipoib": "false"}


def test_a_missing_file_is_refused_with_a_sentence_not_a_traceback(tmp_path: Path, capsys):
    missing = tmp_path / "absent.json"
    for argv in (
        ["results", "validate", str(missing)],
        ["results", "summarize", str(missing)],
        ["fold-accept", "--reference", str(missing), "--candidate", str(missing)],
    ):
        assert cli.main(argv) == 2, argv
        out = capsys.readouterr().out
        assert "absent.json" in out and "Traceback" not in out, argv


def test_summarize_with_no_records_says_so(tmp_path: Path, capsys):
    p = write_result(tmp_path, [])
    assert cli.main(["results", "summarize", str(p)]) == 0
    assert capsys.readouterr().out.strip() == f"no records in {p}"
