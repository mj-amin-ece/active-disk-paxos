"""The tests of the figures' comparison.

They pin the campaign's points and the reading of the role's result files and the register dumps into points. The
paper's four files are read the same way. The comparison runs at the same points with the 5 % rule by the metric's
direction. A missing point is refused by name. The page's table is pinned too."""

import importlib.util
import json
import subprocess
import sys
from pathlib import Path

import pytest

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("figures", HERE / "figures.py")
assert spec is not None and spec.loader is not None
figures = importlib.util.module_from_spec(spec)
sys.modules["figures"] = figures
spec.loader.exec_module(figures)


def result(path: Path, play: str, variables: dict[str, str], records: list[tuple[str, str, dict[str, str]]]) -> None:
    path.write_text(
        json.dumps(
            {
                "schema": 1,
                "run": {
                    "started": "2026-11-01T10:00:00Z",
                    "finished": "2026-11-01T10:01:00Z",
                    "tier": "t",
                    "play": play,
                    "variables": variables,
                    "commit": "abc",
                    "dirty": False,
                },
                "nodes": [],
                "raw": {},
                "records": [{"host": h, "prefix": p, "fields": f} for h, p, f in records],
            }
        )
    )


def test_the_campaigns_points_are_the_papers_grids():
    vr = figures.points("vr")
    assert len(vr) == 81 and {p.vars["requests"] for p in vr if p.vars["backend"] == "rdma"} == {"1000000"}
    assert {p.vars["load"] for p in vr} == {"1", "2", "4", "8", "16", "32", "64", "128", "256"}
    fd = figures.points("fd")
    assert len(fd) == 13 * 4 and {p.vars["x_us"] for p in fd} == {str(x) for x in figures.FD_X_US}
    assert figures.FD_X_US[:3] == [10, 25, 63] and figures.FD_X_US[-1] == 630957
    assert {p.vars["fp_node_offset"] for p in fd if "ring" in p.vars["fd_flags"]} == {"0", "3", "6"}
    regs = figures.points("registers")
    assert len(regs) == 12 and {
        (p.vars["binary"], p.vars["client_procs"]) for p in regs if p.vars["backend"] == "afxdp"
    } == {("abd_ycsb", "1")}
    dsm = figures.points("dsm")
    assert len(dsm) == 48 and {p.vars["node_count"] for p in dsm} == {"3", "5", "7", "9"}
    # The register plays' actives serve until run_timeout: the points carry a bound sized to their load.
    assert {p.vars["run_timeout"] for p in dsm} == {"90"} and {p.vars["run_timeout"] for p in regs} == {"120"}
    assert len({p.slug for p in vr + fd + regs + dsm}) == 81 + 52 + 12 + 48
    # The keys the readers produce: a register run its two kinds, a sweep run its two roles, a detector run its state.
    assert len(figures.keys("registers")) == 24 and ("rdma_onesided/50/2", "u") in figures.keys("registers")
    assert len(figures.keys("dsm")) == 96 and ("udp_message", "n=9 2w2r r") in figures.keys("dsm")
    assert ("ukharon_fp/udp/tuned", "63") in figures.keys("fd", "tuned") and ("udp f=1", "256") in figures.keys("vr")


def test_vr_points_are_read_from_the_result_file(tmp_path: Path):
    result(
        tmp_path / "vr-udp-f1-l8.json",
        "vr.yaml",
        {"backend": "udp", "f": "1", "load": "8", "requests": "200000"},
        [
            (
                "node4",
                "VR-RESULT",
                {
                    "backend": "UDP",
                    "requests": "200000",
                    "load": "8",
                    "throughput_ops": "61000.5",
                    "p50_us": "120.5",
                    "p99_us": "300",
                },
            )
        ],
    )
    ours = figures.load_results("vr", tmp_path)
    assert list(ours) == [("udp f=1", "8")]
    assert ours[("udp f=1", "8")] == {"throughput_ops": 61000.5, "p50_us": 120.5, "p99_us": 300.0}


def test_fd_points_take_fp_per_min_per_link_as_the_pooled_rate(tmp_path: Path):
    # The paper's `fp_per_min_per_link` is the total over the nodes divided by the minutes and the total links. It is
    # not the median of the nodes' rates: one noisy node reads 9× lower under the median.
    def summary(fp):
        return {
            "variant": "fide_mcast_fp",
            "hb_us": "10",
            "timeout_us": "63",
            "links": "2",
            "fp": fp,
            "elapsed_s": "60",
            "fp_per_min": str(int(fp)),
        }

    result(
        tmp_path / "fd-fide-rdma-63.json",
        "ukharon_fp.yaml",
        {
            "backend": "rdma",
            "x_us": "63",
            "hb_us": "10",
            "fd_flags": "--topology all --plane mcast --detect deadline --probe",
            "fd_isolation": "high",
        },
        [
            ("node1", "FD-FP-SUMMARY", summary("100")),
            ("node2", "FD-FP-SUMMARY", summary("200")),
            ("node3", "FD-FP-SUMMARY", summary("400")),
        ],
    )
    ours = figures.load_results("fd", tmp_path)
    assert ours[("fide_mcast_fp/rdma/tuned", "63")]["fp_per_min_per_link"] == pytest.approx(
        700 / 1 / 6
    )  # 700 in one minute over six links


def test_dsm_points_average_the_nodes_of_a_role(tmp_path: Path):
    result(
        tmp_path / "dsm-udp-n9-2w2r.json",
        "dsm.yaml",
        {"backend": "udp", "dsm_mode": "message", "node_count": "9", "writers": "2", "readers": "2"},
        [
            ("node1", "DSM-RESULT", {"role": "w", "thr_ops_s": "100", "p50_us": "10", "p99_us": "20"}),
            ("node2", "DSM-RESULT", {"role": "w", "thr_ops_s": "300", "p50_us": "30", "p99_us": "40"}),
            ("node3", "DSM-RESULT", {"role": "r", "thr_ops_s": "1000", "p50_us": "1", "p99_us": "2"}),
            ("node4", "DSM-RESULT", {"role": "r", "thr_ops_s": "3000", "p50_us": "3", "p99_us": "4"}),
        ],
    )
    ours = figures.load_results("dsm", tmp_path)
    assert ours[("udp_message", "n=9 2w2r w")] == {"thr_ops_s": 200.0, "p50_us": 20.0, "p99_us": 30.0}
    assert ours[("udp_message", "n=9 2w2r r")] == {"thr_ops_s": 2000.0, "p50_us": 2.0, "p99_us": 3.0}


def test_register_points_take_the_percentiles_over_every_dump(tmp_path: Path):
    result(
        tmp_path / "registers-rdma_onesided-50-2.json",
        "abd_ycsb.yaml",
        {"binary": "abd_ycsb", "backend": "rdma", "ycsb_mode": "onesided", "get_pct": "50", "payload": "2"},
        [],
    )
    dumps = tmp_path / "registers-rdma_onesided-50-2.dumps" / "node4" / "tmp" / "abd-ycsb"
    dumps.mkdir(parents=True)
    (dumps / "c01.csv").write_text("kind,us\n" + "".join(f"g,{v}\n" for v in range(1, 101)) + "u,500\n")
    (dumps / "c02.csv").write_text("kind,us\n" + "".join(f"g,{v}\n" for v in range(101, 201)) + "u,700\n")
    ours = figures.load_results("registers", tmp_path)
    assert ours[("rdma_onesided/50/2", "g")] == {"p50_us": 100.0, "p99_us": 198.0}
    assert ours[("rdma_onesided/50/2", "u")] == {"p50_us": 500.0, "p99_us": 700.0}


def test_the_papers_vr_series_are_the_commpass_rows(tmp_path: Path):
    csv = tmp_path / "results.csv"
    csv.write_text(
        "system,variant,f,replicas,load,requests,throughput_ops,p50_us,p90_us,p95_us,p99_us\n"
        "commpass,udp,1,3,8,200000,58000,125.0,,,310\n"
        "electrode,accelerated,1,3,8,400000,90000,80,,,200\n"
    )
    theirs = figures.paper_series("vr", csv)
    assert theirs == {("udp f=1", "8"): {"throughput_ops": 58000.0, "p50_us": 125.0, "p99_us": 310.0}}


def test_the_papers_fd_series_come_from_the_four_files_at_ten_microseconds(tmp_path: Path):
    header = "example,backend,hb_us,x_us,run_s,n_nodes,n_monitors,links,fp,fp_per_min,fp_per_min_per_link\n"
    (tmp_path / "results_ukfp_untuned.csv").write_text(
        header + "ukharon_fp,udp,10,63,600,3,3,3,60,6.0,2.0\nukharon_fp,udp,50,63,600,3,3,3,6,0.6,0.2\n"
    )
    (tmp_path / "results_ukfp_tuned.csv").write_text(header + "ukharon_fp,udp,10,63,600,3,3,3,30,3.0,1.0\n")
    (tmp_path / "results_untuned.csv").write_text(header + "fide_mcast_fp,rdma,10,63,600,3,3,6,60,6.0,1.0\n")
    (tmp_path / "results_tuned.csv").write_text(header + "fide_mcast_fp,rdma,10,63,600,3,3,6,12,1.2,0.2\n")
    theirs = figures.paper_series("fd", tmp_path)
    assert theirs == {
        ("ukharon_fp/udp/stock", "63"): {"fp_per_min_per_link": 2.0},
        ("ukharon_fp/udp/tuned", "63"): {"fp_per_min_per_link": 1.0},
        ("fide_mcast_fp/rdma/stock", "63"): {"fp_per_min_per_link": 1.0},
        ("fide_mcast_fp/rdma/tuned", "63"): {"fp_per_min_per_link": 0.2},
    }


def test_the_papers_register_quantiles_and_node_sweep_are_grouped_like_ours(tmp_path: Path):
    q = tmp_path / "samples_q.csv"
    q.write_text(
        "series,binary,backend,mode,get_pct,dist,registers,clients,payload,servers,nodes,rep,node,kind,us\n"
        + "".join(f"rdma_onesided,abd_ycsb,rdma,onesided,50,zipf,1,16,2,3,7,1,all,g,{v}\n" for v in range(1, 101))
        + "rdma_onesided,abd_ycsb,rdma,onesided,50,zipf,3,16,2,3,7,1,all,g,9999\n"
    )
    theirs = figures.paper_series("registers", tmp_path)
    assert theirs == {("rdma_onesided/50/2", "g"): {"p50_us": 50.0, "p99_us": 99.0}}
    d = tmp_path / "results-final.csv"
    d.write_text(
        "series,backend,mode,n,writers,readers,rep,node,role,ops,fast_reads,thr_ops_s,p50_us,p99_us,p999_us,source_file\n"
        "udp_message,udp,message,9,2,2,1,node1,w,20000,0,100,10,20,30,a.json\n"
        "udp_message,udp,message,9,2,2,2,node1,w,20000,0,300,30,40,50,b.json\n"
    )
    assert figures.paper_series("dsm", d) == {
        ("udp_message", "n=9 2w2r w"): {"thr_ops_s": 200.0, "p50_us": 20.0, "p99_us": 30.0}
    }


def test_compare_matches_points_and_flags_the_bound():
    ours = {("udp f=1", "8"): {"throughput_ops": 94.0, "p50_us": 105.0, "p99_us": 104.9}}
    theirs = {("udp f=1", "8"): {"throughput_ops": 100.0, "p50_us": 100.0, "p99_us": 100.0}}
    rows = figures.compare(ours, theirs, [("udp f=1", "8")])
    by = {r.metric: r for r in rows}
    assert by["throughput_ops"].over_bound and by["throughput_ops"].delta_pct == pytest.approx(-6.0)
    assert not by["p50_us"].over_bound and by["p50_us"].delta_pct == pytest.approx(5.0)  # exactly the bound is within
    assert not by["p99_us"].over_bound


def test_a_missing_point_is_refused_by_name():
    theirs = {("udp f=1", "64"): {"throughput_ops": 1.0}}
    with pytest.raises(ValueError, match=r"udp f=1 load=64: no result"):
        figures.compare({}, theirs, [("udp f=1", "64")], x_name="load")
    with pytest.raises(ValueError, match=r"udp f=1 load=64: not in the paper's series"):
        figures.compare({("udp f=1", "64"): {"throughput_ops": 1.0}}, {}, [("udp f=1", "64")], x_name="load")


def test_render_puts_the_paper_beside_ours():
    rows = figures.compare(
        {("udp f=1", "8"): {"p50_us": 110.0}}, {("udp f=1", "8"): {"p50_us": 100.0}}, [("udp f=1", "8")], x_name="load"
    )
    text = figures.render(rows, "vr")
    assert "| udp f=1 | 8 | p50_us | 100.0 | 110.0 | +10.0 % | over |" in text
    assert "1 of 1 over the bound" in text


# The node sweep on the tree against the paper's tag deployed beside it, both read from their result files into one
# table. The tree's files follow the schema of the run role, the tag's hold its own map of DSM-RESULT lines. A point short
# of a role's nodes is flagged, not averaged over fewer.
def tag_result(
    path: Path, backend: str, mode: str, n: int, writers: int, readers: int, lines: dict[str, list[str]]
) -> None:
    path.write_text(
        json.dumps(
            {
                "system": "commpass-dsm",
                "backend": backend,
                "mode": mode,
                "writers": writers,
                "readers": readers,
                "ops": 20000,
                "use_ipoib": False,
                "replicas": n,
                "hosts": [f"node{i}" for i in range(1, n + 1)],
                "results": lines,
            }
        )
    )


def test_sweep_rows_put_the_tag_beside_the_tree_at_every_point(tmp_path: Path):
    tree, tag = tmp_path / "tree", tmp_path / "tag"
    tree.mkdir()
    tag.mkdir()
    result(
        tree / "dsm-rdma_onesided-n3-1w1r.json",
        "dsm.yaml",
        {"backend": "rdma", "dsm_mode": "onesided", "node_count": "3", "writers": "1", "readers": "1"},
        [
            ("node1", "DSM-RESULT", {"role": "w", "thr_ops_s": "90000", "p50_us": "10.5", "p99_us": "17"}),
            ("node2", "DSM-RESULT", {"role": "r", "thr_ops_s": "250000", "p50_us": "3.6", "p99_us": "6"}),
        ],
    )
    tag_result(
        tag / "dsm-rdma_onesided-n3-1w1r.json",
        "rdma",
        "onesided",
        3,
        1,
        1,
        {
            "node1": [
                "DSM-RESULT role=w node=node1 backend=rdma mode=onesided ops=20000 thr_ops_s=150000 p50_us=6.1 p99_us=12"
            ],
            "node2": [
                "DSM-RESULT role=r node=node2 backend=rdma mode=onesided ops=20000 thr_ops_s=260000 p50_us=3.7 p99_us=7.4"
            ],
        },
    )
    rows = figures.sweep_rows(tag, tree)
    by = {(r.series, r.x, r.metric): r for r in rows}
    w = by[("rdma_onesided", "n=3 1w1r w", "thr_ops_s")]
    assert (w.theirs, w.ours) == (150000.0, 90000.0) and w.over_bound
    r = by[("rdma_onesided", "n=3 1w1r r", "p50_us")]
    assert (r.theirs, r.ours) == (3.7, 3.6) and not r.over_bound
    assert len(rows) == 6


def test_a_point_short_of_a_roles_nodes_is_flagged_not_averaged(tmp_path: Path):
    tree, tag = tmp_path / "tree", tmp_path / "tag"
    tree.mkdir()
    tag.mkdir()
    result(
        tree / "dsm-rdma_message-n9-2w1r.json",
        "dsm.yaml",
        {"backend": "rdma", "dsm_mode": "message", "node_count": "9", "writers": "2", "readers": "1"},
        [
            (
                "node1",
                "DSM-RESULT",
                {"role": "w", "thr_ops_s": "30000", "p50_us": "27", "p99_us": "48"},
            ),  # the second writer lost its result
            ("node3", "DSM-RESULT", {"role": "r", "thr_ops_s": "38000", "p50_us": "24", "p99_us": "52"}),
        ],
    )
    tag_result(
        tag / "dsm-rdma_message-n9-2w1r.json",
        "rdma",
        "message",
        9,
        2,
        1,
        {
            "node1": ["DSM-RESULT role=w node=node1 thr_ops_s=57000 p50_us=17 p99_us=37"],
            "node2": ["DSM-RESULT role=w node=node2 thr_ops_s=58000 p50_us=17 p99_us=37"],
            "node3": ["DSM-RESULT role=r node=node3 thr_ops_s=94000 p50_us=10 p99_us=25"],
        },
    )
    with pytest.raises(ValueError, match=r"dsm-rdma_message-n9-2w1r.*tree.*role w.*1 of 2"):
        figures.sweep_rows(tag, tree)


def test_the_tags_play_declares_every_point_variable_or_the_point_is_refused(tmp_path: Path):
    play = tmp_path / "dsm.yaml"
    play.write_text(
        '- hosts: all\n  vars:\n    backend: udp\n    dsm_mode: auto\n    writers: 1\n    readers: 1\n    ops: 10000\n    results_file: ""\n    run_timeout: 320\n    node_count: 0\n  tasks: []\n'
    )
    assert (
        figures.undeclared_variables(
            play,
            {
                "backend": "rdma",
                "dsm_mode": "onesided",
                "node_count": "3",
                "writers": "1",
                "readers": "1",
                "ops": "20000",
                "run_timeout": "90",
            },
        )
        == []
    )
    assert figures.undeclared_variables(play, {"backend": "rdma", "perf_wrapper": "perf record"}) == ["perf_wrapper"]


def test_the_sweep_table_names_the_trees_fabrics(tmp_path: Path):
    tree, tag = tmp_path / "tree", tmp_path / "tag"
    tree.mkdir()
    tag.mkdir()
    result(
        tree / "dsm-rdma_onesided-n3-1w1r.json",
        "dsm.yaml",
        {"backend": "rdma", "dsm_mode": "onesided", "node_count": "3", "writers": "1", "readers": "1"},
        [
            (
                "node1",
                "DSM-RESULT",
                {"role": "w", "fabric": "roce", "thr_ops_s": "90000", "p50_us": "10.5", "p99_us": "17"},
            ),
            (
                "node2",
                "DSM-RESULT",
                {"role": "r", "fabric": "roce", "thr_ops_s": "250000", "p50_us": "3.6", "p99_us": "6"},
            ),
        ],
    )
    tag_result(
        tag / "dsm-rdma_onesided-n3-1w1r.json",
        "rdma",
        "onesided",
        3,
        1,
        1,
        {
            "node1": ["DSM-RESULT role=w node=node1 thr_ops_s=150000 p50_us=6.1 p99_us=12"],
            "node2": ["DSM-RESULT role=r node=node2 thr_ops_s=260000 p50_us=3.7 p99_us=7.4"],
        },
    )
    assert figures.sweep_fabrics(tree) == {"roce"}
    assert figures.sweep_fabrics(tag) == set(), "the tag's record names no fabric"


def test_a_tag_record_without_its_roles_is_refused_by_name(tmp_path: Path):
    tag = tmp_path / "tag"
    tag.mkdir()
    (tag / "dsm-rdma_onesided-n3-1w1r.json").write_text(json.dumps({"system": "commpass-dsm", "results": {}}))
    with pytest.raises(ValueError, match=r"dsm-rdma_onesided-n3-1w1r.json.*writers"):
        figures.load_tag_results(tag)


# The figures are compared with the previous close, read from the "tree" column of its page, not with the paper's data. The
# bound is the one between two trees of the overhaul.
def test_the_parity_pages_tree_column_is_read_as_a_series(tmp_path: Path):
    page = tmp_path / "parity-figures.md"
    page.write_text(
        "## VR\n\n| series | load | metric | paper | tree | Δ % | within |\n|---|---|---|---|---|---|---|\n"
        "| udp f=1 | 8 | p50_us | 100.0 | 110.0 | +10.0 % | over |\n| udp f=1 | 8 | throughput_ops | 50000 | 52000.5 | +4.0 % | yes |\n"
        "\n3 of 10 over the bound.\n"
    )
    theirs = figures.close_series(page)
    assert theirs == {("udp f=1", "8"): {"p50_us": 110.0, "throughput_ops": 52000.5}}
    # The page's paper column is the tag on the hosts of the time: the reference for a tag run on today's hosts.
    assert figures.close_series(page, "paper") == {("udp f=1", "8"): {"p50_us": 100.0, "throughput_ops": 50000.0}}


def test_compare_close_takes_the_paper_column_as_the_reference_for_a_tag_run_and_several_points(tmp_path: Path):
    page = tmp_path / "parity-figures.md"
    page.write_text(
        "| series | load | metric | paper | tree | Δ % | within |\n|---|---|---|---|---|---|---|\n"
        "| udp f=1 | 8 | p50_us | 100.0 | 110.0 | +10.0 % | over |\n| udp f=1 | 64 | p50_us | 800.0 | 700.0 | -12.5 % | yes |\n"
        "| udp f=1 | 128 | p50_us | 1600.0 | 1500.0 | -6.3 % | yes |\n"
    )
    results = tmp_path / "vr"
    results.mkdir()
    for load, p50 in (("8", "104.0"), ("64", "900.0")):
        result(
            results / f"vr-udp-f1-hit{load}.json",
            "vr.yaml",
            {"backend": "udp", "f": "1", "load": load, "requests": "200000"},
            [
                (
                    "node4",
                    "VR-RESULT",
                    {
                        "backend": "UDP",
                        "requests": "200000",
                        "load": load,
                        "throughput_ops": "1",
                        "p50_us": p50,
                        "p99_us": "1",
                    },
                )
            ],
        )
    r = subprocess.run(
        [
            sys.executable,
            str(HERE / "figures.py"),
            "compare-close",
            "vr",
            str(results),
            str(page),
            "--against",
            "paper",
            "--only",
            "udp f=1:8,udp f=1:64",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert r.returncode == 0, r.stderr
    assert "| series | load | metric | paper | tree | Δ % | within |" in r.stdout
    assert "| udp f=1 | 8 | p50_us | 100.0 | 104.0 | +4.0 % | yes |" in r.stdout
    assert "| udp f=1 | 64 | p50_us | 800.0 | 900.0 | +12.5 % | over |" in r.stdout
    assert "128" not in r.stdout, "the points named alone; the third point's result is absent and not asked for"


def test_compare_close_puts_paritys_close_beside_the_campaign(tmp_path: Path):
    page = tmp_path / "parity-figures.md"
    page.write_text(
        "| series | load | metric | paper | tree | Δ % | within |\n|---|---|---|---|---|---|---|\n| udp f=1 | 8 | p50_us | 100.0 | 110.0 | +10.0 % | over |\n"
    )
    results = tmp_path / "vr"
    results.mkdir()
    result(
        results / "vr-udp-f1-l8.json",
        "vr.yaml",
        {"backend": "udp", "f": "1", "load": "8", "requests": "200000"},
        [
            (
                "node4",
                "VR-RESULT",
                {
                    "backend": "UDP",
                    "requests": "200000",
                    "load": "8",
                    "throughput_ops": "61000.5",
                    "p50_us": "120.5",
                    "p99_us": "300",
                },
            )
        ],
    )
    rows = figures.compare(figures.load_results("vr", results), figures.close_series(page), [("udp f=1", "8")], "load")
    text = figures.render(rows, "vr").replace("| paper |", "| parity close |")
    assert "| series | load | metric | parity close | tree | Δ % | within |" in text
    assert "| udp f=1 | 8 | p50_us | 110.0 | 120.5 | +9.5 % | over |" in text
    import subprocess

    r = subprocess.run(
        [
            sys.executable,
            str(HERE / "figures.py"),
            "compare-close",
            "vr",
            str(results),
            str(page),
            "--only",
            "udp f=1:8",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert r.returncode == 0, r.stderr
    assert "| parity close |" in r.stdout and "+9.5 %" in r.stdout


# A point is done when its file carries the record its play prints, not when the file exists. A campaign that collides
# with a deploy leaves result files with the client's banner alone, and the resumable runners must run those points
# again.
def test_a_result_file_is_complete_only_with_its_plays_record(tmp_path: Path):
    good = tmp_path / "vr-udp-f1-l8.json"
    result(
        good,
        "vr.yaml",
        {"backend": "udp", "f": "1", "load": "8"},
        [("node4", "VR-RESULT", {"backend": "UDP", "throughput_ops": "1", "p50_us": "1", "p99_us": "1"})],
    )
    assert figures.complete(good)
    broken = tmp_path / "vr-udp-f1-l128.json"
    result(broken, "vr.yaml", {"backend": "udp", "f": "1", "load": "128"}, [])
    assert not figures.complete(broken)
    detector = tmp_path / "fd-x.json"
    result(
        detector,
        "ukharon_fp.yaml",
        {"backend": "udp"},
        [("node1", "FD-FP-SUMMARY", {"fp": "3", "elapsed_s": "60", "links": "1", "fp_per_min": "3"})],
    )
    assert figures.complete(detector), (
        "the detectors' figure runs ukharon_fp.yaml (the false-positive play), whose record is FD-FP-SUMMARY"
    )
    sweep = tmp_path / "fd-y.json"
    result(sweep, "ukharon.yaml", {"backend": "udp"}, [("node1", "FD-CONFIG", {"hb_ms": "1"})])
    assert figures.complete(sweep), "the kill play's own enforced record"
    registers = tmp_path / "dsm-x.json"
    result(registers, "dsm.yaml", {"backend": "udp"}, [("node1", "DSM-READY", {"node": "node1"})])
    assert not figures.complete(registers), "a ready line is not the result"
    assert not figures.complete(tmp_path / "missing.json")
    import subprocess

    assert (
        subprocess.run(
            [sys.executable, str(HERE / "figures.py"), "complete", str(good)], capture_output=True, check=False
        ).returncode
        == 0
    )
    assert (
        subprocess.run(
            [sys.executable, str(HERE / "figures.py"), "complete", str(broken)], capture_output=True, check=False
        ).returncode
        == 1
    )


def test_the_figures_recipe_passes_the_state_to_the_detectors_script_alone():
    """The `figures` recipe passes the state word to fd.sh alone.

    The script fd.sh takes the state. The scripts vr.sh and registers.sh take the tier and the directory alone:
    registers.sh reads a state word as an unknown option and fails at the call."""
    recipe = next(
        hit
        for hit in (HERE.parents[2] / "justfile").read_text().splitlines()
        if hit.strip().startswith("analysis/milestone/figures/{{figure}}.sh")
    )
    assert 'if figure == "fd" { state } else { "" }' in recipe, recipe


def dry_run(script: str, *args: str, env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    """A figures script with FIGURES_DRY_RUN set: run_point prints the point instead of running the play."""
    import os

    e = {**os.environ, "COMMPASS_CLOUDLAB_USER": "nobody", "FIGURES_DRY_RUN": "1", **(env or {})}
    return subprocess.run(["bash", str(HERE / script), *args], capture_output=True, text=True, env=e, check=False)


def dry_points(r: subprocess.CompletedProcess[str]) -> list[str]:
    return [hit.split("[dry] ", 1)[1] for hit in r.stdout.splitlines() if "[dry] " in hit]


def test_vr_and_fd_scripts_run_the_named_points_alone(tmp_path: Path):
    """`--only slug,slug` on vr.sh and fd.sh runs the named points, not the whole grid.

    The rows over the bound get a second pass, and the tag beside the tree, at their own points."""
    r = dry_run("vr.sh", "--only", "vr-udp-f2-l8,vr-rdma-f3-l256", "some-tier", str(tmp_path / "vr"))
    assert r.returncode == 0, r.stderr
    points = dry_points(r)
    assert [p.split()[0] for p in points] == ["vr-udp-f2-l8", "vr-rdma-f3-l256"], points
    r = dry_run(
        "fd.sh", "--only", "fd-ukharon_fp-rdma-63,fd-ukharon_fp-udp-398", "some-tier", str(tmp_path / "fd"), "tuned"
    )
    assert r.returncode == 0, r.stderr
    points = dry_points(r)
    assert sorted(p.split()[0] for p in points) == ["fd-ukharon_fp-rdma-63", "fd-ukharon_fp-udp-398"], points
    assert all("fd_isolation=high" in p for p in points), "the state's variables ride along"


def test_vr_script_runs_the_tags_tree_through_the_tags_play(tmp_path: Path):
    """`vr.sh --tree tag` runs the plays of the tag's worktree.

    TAG_ANSIBLE_DIR names the worktree's plays (/tmp/commpass-paper/ansible by default, where tag.sh puts them). Every
    point carries the tag's build directory and the release preset. A point whose variable the tag's play does not
    declare is skipped by name (figures.py tag-check), as registers.sh does."""
    tag = tmp_path / "tag" / "commpass"
    tag.mkdir(parents=True)
    import yaml

    vr_vars = yaml.safe_load(
        subprocess.run(
            [sys.executable, str(HERE / "figures.py"), "points", "vr"], capture_output=True, text=True, check=True
        )
        .stdout.splitlines()[0]
        .split("\t")[2]
    )
    (tag / "vr.yaml").write_text(yaml.safe_dump([{"hosts": "all", "vars": dict.fromkeys(vr_vars, "x"), "tasks": []}]))
    r = dry_run(
        "vr.sh",
        "--tree",
        "tag",
        "--only",
        "vr-udp-f1-l1,vr-afxdp-f3-l64",
        "some-tier",
        str(tmp_path / "vr"),
        env={"TAG_ANSIBLE_DIR": str(tmp_path / "tag")},
    )
    assert r.returncode == 0, r.stderr
    points = dry_points(r)
    assert [p.split()[0] for p in points] == ["vr-udp-f1-l1", "vr-afxdp-f3-l64"], points
    assert all("base_dir=/local/commpass-paper" in p and "build_preset=release" in p for p in points), points
    (tag / "vr.yaml").write_text(yaml.safe_dump([{"hosts": "all", "vars": {"backend": "x"}, "tasks": []}]))
    r = dry_run(
        "vr.sh",
        "--tree",
        "tag",
        "--only",
        "vr-udp-f1-l1",
        "some-tier",
        str(tmp_path / "vr2"),
        env={"TAG_ANSIBLE_DIR": str(tmp_path / "tag")},
    )
    assert r.returncode == 0 and dry_points(r) == [], (r.stdout, r.stderr)
    assert "vr-udp-f1-l1" in r.stderr and "undeclared" in r.stderr


def test_registers_script_runs_the_before_tree_through_the_trees_plays(tmp_path: Path):
    """`registers.sh --tree before` runs the before tree through the tree's own plays, as ab.sh runs it.

    The before tree is /local/commpass-before, the old tree of the A/B. A sweep series runs on the two trees,
    alternating, when the figure's rows against the previous close are over the bound on the same hosts."""
    r = dry_run("registers.sh", "--tree", "before", "--series", "udp_message", "some-tier", str(tmp_path / "before"))
    assert r.returncode == 0, r.stderr
    points = dry_points(r)
    assert points and all(p.startswith("dsm-udp_message-") for p in points), points
    assert all("base_dir=/local/commpass-before" in p and "build_preset" not in p for p in points), (
        "the A/B's old tree, the plays' default preset"
    )


def tag_vr_result(path: Path, variant: str, f: str, load: str, lines: list[str]) -> None:
    """The VR result file of the paper's tag: the record of its own play.

    The record is `system: commpass` and the client's stdout lines by host."""
    path.write_text(
        json.dumps(
            {
                "system": "commpass",
                "variant": variant,
                "f": int(f),
                "load": int(load),
                "requests": 200000,
                "clients": 1,
                "retransmit_ms": 10,
                "client_host": "node4",
                "client_hosts": ["node4"],
                "client_stdout": repr(lines),
                "client_stdouts": {"node4": lines},
                "replicas": [],
                "replica_hosts": [],
                "cpu_before": {},
                "cpu_after": {},
            }
        )
    )


def test_the_tags_vr_results_are_read_through_its_own_record(tmp_path: Path):
    """`vr.sh --tree tag` writes the result files of the tag's play, and the reader takes them beside the tree's.

    The client's VR-RESULT line is in `client_stdouts` by host, the point in `variant`, `f`, `load`. `complete` knows
    the shape: a tag point whose file is there must not read as without a result."""
    d = tmp_path / "vr"
    d.mkdir()
    tag_vr_result(
        d / "vr-afxdp-f1-l128.json",
        "afxdp",
        "1",
        "128",
        [
            "[INFO] Discovering nodes...",
            "VR-RESULT backend=AF_XDP requests=200000 load=128 client_node=0 clients=1 retransmit_ms=10 "
            "throughput_ops=249117 p50_us=464.479 p99_us=2717.84 p999_us=4494.45 max_us=5370.27 mean_us=518.605",
        ],
    )
    tag_vr_result(d / "vr-udp-f2-l8.json", "udp", "2", "8", ["[INFO] Discovering nodes...", "the client died"])
    got = figures.load_results("vr", d)
    assert got == {("afxdp f=1", "128"): {"throughput_ops": 249117.0, "p50_us": 464.479, "p99_us": 2717.84}}
    assert figures.complete(d / "vr-afxdp-f1-l128.json")
    assert not figures.complete(d / "vr-udp-f2-l8.json"), "no VR-RESULT line: the point is run again"


def test_vr_script_runs_the_before_tree_and_any_deployed_tree(tmp_path: Path):
    """`vr.sh --tree before` runs the before tree of the milestones through the tree's plays, as registers.sh does.

    `--tree /local/<dir>` runs any tree deployed beside it: an earlier close deployed on the hosts of today shows the
    tree's own history at the points over the bound."""
    r = dry_run("vr.sh", "--tree", "before", "--only", "vr-rdma-f3-l8", "some-tier", str(tmp_path / "before"))
    assert r.returncode == 0, r.stderr
    assert dry_points(r) and all(
        "base_dir=/local/commpass-before" in p and "build_preset" not in p for p in dry_points(r)
    )
    r = dry_run(
        "vr.sh", "--tree", "/local/commpass-parity", "--only", "vr-rdma-f3-l8", "some-tier", str(tmp_path / "parity")
    )
    assert r.returncode == 0, r.stderr
    assert dry_points(r) and all("base_dir=/local/commpass-parity" in p for p in dry_points(r))
    r = dry_run("vr.sh", "--tree", "elsewhere", "some-tier", str(tmp_path / "x"))
    assert r.returncode == 2 and "tree, tag, before or a deployed tree's path" in r.stderr


def test_beside_puts_several_runs_next_to_the_pages_two_columns(tmp_path: Path):
    """`figures.py beside <figure> <page> --only points label=dir ...` prints one table at the named points.

    The table has the page's paper and tree columns and one column per run directory, read from the result files. The
    runs are the tag, the before tree and an earlier close on the hosts of today, beside the tree."""
    page = tmp_path / "parity-figures.md"
    page.write_text(
        "| series | load | metric | paper | tree | Δ % | within |\n|---|---|---|---|---|---|---|\n"
        "| rdma f=3 | 8 | p50_us | 22.2 | 13.6 | -38.7 % | yes |\n| rdma f=3 | 8 | throughput_ops | 333000.0 | 565701.0 | +69.9 % | yes |\n"
    )
    runs = {}
    for label, p50 in (("tag", "24.3"), ("tree", "17.5")):
        d = tmp_path / label
        d.mkdir()
        result(
            d / "vr-rdma-f3-l8.json",
            "vr.yaml",
            {"backend": "rdma", "f": "3", "load": "8", "requests": "1000000"},
            [
                (
                    "node8",
                    "VR-RESULT",
                    {
                        "backend": "RDMA",
                        "requests": "1000000",
                        "load": "8",
                        "throughput_ops": "451086",
                        "p50_us": p50,
                        "p99_us": "21.2",
                    },
                )
            ],
        )
        runs[label] = d
    r = subprocess.run(
        [
            sys.executable,
            str(HERE / "figures.py"),
            "beside",
            "vr",
            str(page),
            "--only",
            "rdma f=3:8",
            f"tag={runs['tag']}",
            f"tree={runs['tree']}",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert r.returncode == 0, r.stderr
    assert "| series | load | metric | paper | parity close | tag | tree |" in r.stdout
    assert "| rdma f=3 | 8 | p50_us | 22.2 | 13.6 | 24.3 | 17.5 |" in r.stdout
    assert "| rdma f=3 | 8 | throughput_ops | 333000.0 | 565701.0 | 451086.0 | 451086.0 |" in r.stdout
