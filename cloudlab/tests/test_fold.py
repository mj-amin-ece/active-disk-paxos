"""Fold acceptance: a candidate program replaces a reference one only once it reproduces its record shapes."""

import json
from pathlib import Path

from tools import fold_accept as fa

REFERENCE = {
    "node1": [
        "me: ring index 0/2 succ=1 pred=1 protocol UDP",
        "FD-CONFIG node=node1 index=0 n=2 variant=poll hb_ms=100 check_ms=250 isolation=none backend=UDP t_real_ns=1 t_steady_ns=2",
        "FD-SUSPECT pred=1 name=node2 t_real_ns=3 t_steady_ns=4 last_hb_real_ns=5 last_hb_steady_ns=6 pred_hb=7",
    ],
    "node2": [
        "FD-CONFIG node=node2 index=1 n=2 variant=poll hb_ms=100 check_ms=250 isolation=none backend=UDP t_real_ns=1 t_steady_ns=2",
        "FD-DEATH-PLANNED t_real_ns=8 t_steady_ns=9",
    ],
}


def candidate(**edits: list[str]) -> dict[str, list[str]]:
    out = {h: list(lines) for h, lines in REFERENCE.items()}
    out.update(edits)
    return out


def test_identical_shapes_are_accepted_whatever_the_values_and_banners():
    f = candidate(
        node1=[
            "fd: ring index 0/2",
            "FD-CONFIG node=node1 index=0 n=2 variant=poll hb_ms=100 check_ms=250 isolation=none backend=UDP t_real_ns=99 t_steady_ns=98",
            "FD-SUSPECT pred=1 name=node2 t_real_ns=1 t_steady_ns=1 last_hb_real_ns=1 last_hb_steady_ns=1 pred_hb=1",
            "FD-SUSPECT pred=1 name=node2 t_real_ns=2 t_steady_ns=2 last_hb_real_ns=2 last_hb_steady_ns=2 pred_hb=2",
        ]
    )
    assert fa.compare(REFERENCE, f) == []


def test_a_missing_field_is_a_difference_that_names_the_shape():
    f = candidate(
        node1=[
            REFERENCE["node1"][1],
            "FD-SUSPECT pred=1 name=node2 t_real_ns=3 t_steady_ns=4 last_hb_steady_ns=6 pred_hb=7",
        ]
    )
    diffs = fa.compare(REFERENCE, f)
    assert any("FD-SUSPECT" in d and "last_hb_real_ns" in d for d in diffs)


def test_shapes_are_compared_over_the_whole_run_not_per_host():
    # The survivors of an all-to-all detector race: the one whose deadline fires first prints FD-SUSPECT,
    # the others print FD-FAILURE-RECV. Which host prints which differs run to run, so the shapes are a
    # property of the run.
    reference = {
        "node1": ["FD-SUSPECT pred=2 name=node3 t_real_ns=1 t_steady_ns=2 last_hb_steady_ns=3"],
        "node2": ["FD-FAILURE-RECV idx=2 name=node3 from=node1 t_real_ns=1 t_steady_ns=2"],
    }
    swapped = {"node1": reference["node2"], "node2": reference["node1"]}
    assert fa.compare(reference, swapped) == []


def test_a_different_variant_token_is_a_difference():
    f = candidate(node2=[REFERENCE["node2"][0].replace("variant=poll", "variant=fp_poll"), REFERENCE["node2"][1]])
    assert any("variant" in d and "fp_poll" in d for d in fa.compare(REFERENCE, f))


def test_a_missing_or_extra_record_family_is_a_difference():
    assert any("FD-DEATH-PLANNED" in d for d in fa.compare(REFERENCE, candidate(node2=[REFERENCE["node2"][0]])))
    assert any(
        "FD-PROBE" in d
        for d in fa.compare(REFERENCE, candidate(node2=REFERENCE["node2"] + ["FD-PROBE peer=0 offset_ns=1 rtt_ns=2"]))
    )


def test_hosts_must_match():
    assert any("node2" in d for d in fa.compare(REFERENCE, {"node1": REFERENCE["node1"]}))


def write_result(tmp_path: Path, raw: dict[str, str]) -> Path:
    """A schema-1 result file whose raw output is the given text per host."""
    from tools import results

    r = results.assemble(
        {h: results.HostOutput(stdout=text) for h, text in raw.items()},
        tier="vm",
        play="ukharon_fp.yaml",
        variables={},
        started="2026-10-19T10:00:00Z",
        finished="2026-10-19T10:01:00Z",
        caps_dir=None,
        repo=tmp_path,
    )
    p = tmp_path / "r.json"
    p.write_text(r.model_dump_json(by_alias=True))
    return p


def test_load_result_lines_reads_a_result_file(tmp_path: Path):
    p = write_result(tmp_path, {"node1": "a\nb\n", "node2": "c"})
    assert fa.load_result_lines(p) == {"node1": ["a", "b"], "node2": ["c"]}


def test_fold_accept_refuses_an_old_shape_file(tmp_path: Path, capsys):
    from tools import cli

    p = tmp_path / "old.json"
    p.write_text(json.dumps({"logs": {"node1": "a"}}))
    assert cli.main(["fold-accept", "--reference", str(p), "--candidate", str(p)]) == 2
    assert "no 'schema' field" in capsys.readouterr().out


def test_several_runs_are_merged_per_host_before_the_comparison():
    # A racy family needs several runs per side: the union of what each
    # program printed over its runs is what the comparison sees.
    run_a = {
        "node1": ["FD-SUSPECT pred=2 name=node3 t_real_ns=1 t_steady_ns=2 last_hb_steady_ns=3"],
        "node2": ["FD-CONFIG node=node2 index=1 n=3"],
    }
    run_b = {
        "node1": ["FD-FAILURE-RECV idx=2 name=node3 from=node2 t_real_ns=1 t_steady_ns=2"],
        "node2": ["FD-CONFIG node=node2 index=1 n=3"],
    }
    merged = fa.merge_runs([run_a, run_b])
    assert merged["node1"] == run_a["node1"] + run_b["node1"]
    assert merged["node2"] == run_a["node2"] + run_b["node2"]
    assert fa.compare(merged, fa.merge_runs([run_b, run_a])) == []
