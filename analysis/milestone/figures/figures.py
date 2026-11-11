#!/usr/bin/env python3
"""The commpass series of the paper's three figures, re-run from the tree and compared with the paper's.

The points are the paper's. The competitors are not re-run.

One source of truth for the campaign's points:
- `points <figure>` prints what each script runs, one line per play run. A line carries the result file's slug, the
  play, its variables as JSON, the point's x (for the detectors the threshold) and the wave.
- `page <figure> <results-dir> <paper-data>` reads the result files of the `commpass_run` role back, with the
  register runs' latency dumps beside them. It reads the paper's series from the data files of the paper's campaigns
  and prints the comparison table at the same points. Those files are not in this repository: the caller names them.

The rule: a commpass series is not worse than the paper's by more than 5 % at any point, or the testbed explains the
difference with evidence. Worse follows the metric's direction: more throughput is better, less latency and fewer
false positives are better. A campaign point without a result, or without a paper point, is refused by name. The page
is never built from fewer points than the campaign has.

The figures and their points:
- `vr`: the VR load sweep on the xl170 (`vr.yaml`). The grid is udp, afxdp and rdma by f 1, 2, 3 by load 1 to 256,
  with one client node on stock nodes. A point sends 200 000 requests (1 000 000 on rdma). The paper's series is the
  `results.csv` of its VR campaign, the untuned, unpinned grid.
- `fd`: the detectors' threshold sweep on the xl170 (`ukharon_fp.yaml`). It runs `ukharon_fp` on udp, afxdp and rdma
  and `fide_mcast_fp` on rdma, with a 10 µs heartbeat. There are thirteen thresholds, every fourth of the paper's
  fifty: the curve's shape at a fifth of the time. Each runs 60 s, stock and tuned. The first wave runs three
  three-node sessions at once, the second runs `fide_mcast_fp` alone. For the tuned state the shield and the tune play
  are the caller's. The configuration does the rest through
  `fd_isolation=high fd_kernel_cores=require fd_queues=0 fd_power=high`. The paper's series is the four files
  `results_{ukfp_,}{untuned,tuned}.csv` of its detector campaign, at `hb_us` 10.
- `registers`: the head-to-head on the r320 (`abd_ycsb.yaml`). Three servers and sixteen client processes on four
  hosts share one register under zipf (four processes on AF_XDP: one per host). The workloads are A (`get_pct` 50) and
  B (95). The series are `rdma_onesided` and `rdma_classic` at the 2-byte word, `rdma_message` at 2 and 64 bytes,
  `udp_message` and `afxdp_message` at 64 bytes. The RDMA series run over the IPoIB plane as the paper ran them, the
  datagram ones over the cluster LAN. The metrics are the percentiles of every operation's latency over every client's
  dump. The paper's series is the `samples_q.csv` of its register campaign, the quantile sample (`node=all`).
- `dsm`: the message-plane node sweep on the r320 (`dsm.yaml`). The series are `{udp,afxdp,rdma}_message` and
  `rdma_onesided`. The points are n 3, 5, 7, 9 at one writer and one reader, and at n 9 the writers by readers grid
  the paper ran, 20 000 ops each. The paper's series is the `results-final.csv` of its node sweep: the mean over
  its nodes and repetitions per role.
"""

from __future__ import annotations

import argparse
import csv
import json
import math
import re
import statistics
import sys
from collections.abc import Iterable
from dataclasses import dataclass
from pathlib import Path

BOUND_PCT = 5.0
HIGHER_IS_BETTER = {"throughput_ops", "thr_ops_s"}

# --- the campaign's grids -------------------------------------------------------------------------------------------

VR_BACKENDS = ["udp", "afxdp", "rdma"]
VR_F = [1, 2, 3]
VR_LOADS = [1, 2, 4, 8, 16, 32, 64, 128, 256]
VR_REQUESTS = {"udp": "200000", "afxdp": "200000", "rdma": "1000000"}

FD_X_US = [10, 25, 63, 158, 398, 1000, 2512, 6310, 15849, 39811, 100000, 251189, 630957]
FD_HB_US = "10"
FD_RUN_S = "60"
FD_FLAGS = {
    "ukharon_fp": "--topology ring --plane send --detect freeze --probe",
    "fide_mcast_fp": "--topology all --plane mcast --detect deadline --probe",
}
# (example, backend, wave, node offset): the first wave's three sessions share the nine nodes, the second runs alone.
FD_SERIES = [
    ("ukharon_fp", "udp", 1, 0),
    ("ukharon_fp", "afxdp", 1, 3),
    ("ukharon_fp", "rdma", 1, 6),
    ("fide_mcast_fp", "rdma", 2, 0),
]
FD_TUNED_VARS = {"fd_isolation": "high", "fd_kernel_cores": "require", "fd_queues": "0", "fd_power": "high"}
FD_STOCK_VARS = {"fd_isolation": "none"}

# (series, binary, backend, mode, payload, client processes per client host, over IPoIB)
REGISTER_SERIES = [
    ("rdma_onesided", "abd_ycsb", "rdma", "onesided", "2", "4", "true"),
    ("rdma_message", "abd_ycsb", "rdma", "message", "2", "4", "true"),
    ("rdma_message", "abd_ycsb", "rdma", "message", "64", "4", "true"),
    ("rdma_classic", "abd_classic", "rdma", "classic", "2", "4", "true"),
    ("udp_message", "abd_ycsb", "udp", "message", "64", "4", "false"),
    ("afxdp_message", "abd_ycsb", "afxdp", "message", "64", "1", "false"),
]
REGISTER_WORKLOADS = ["50", "95"]
REGISTER_OPS = "20000"
# The register plays end on their result lines, so `run_timeout` bounds a stall alone: a discovery hang or an aborted
# load. The bound is sized to the load here: 20 000 ops end within seconds. The plays' default (600 s, for the VM's
# killed-replica cell) would hold a stalled point ten minutes.
REGISTER_RUN_TIMEOUT = "120"
DSM_RUN_TIMEOUT = "90"

DSM_SERIES = [
    ("udp_message", "udp", "message"),
    ("afxdp_message", "afxdp", "message"),
    ("rdma_message", "rdma", "message"),
    ("rdma_onesided", "rdma", "onesided"),
]
DSM_SHAPES = [
    (3, 1, 1),
    (5, 1, 1),
    (7, 1, 1),
    (9, 1, 1),
    (9, 1, 2),
    (9, 1, 4),
    (9, 1, 8),
    (9, 2, 1),
    (9, 4, 1),
    (9, 8, 1),
    (9, 2, 2),
    (9, 4, 4),
]
DSM_OPS = "20000"

X_NAME = {"vr": "load", "fd": "x_us", "registers": "kind", "dsm": "shape"}
PLAY = {"vr": "vr.yaml", "fd": "ukharon_fp.yaml", "registers": "abd_ycsb.yaml", "dsm": "dsm.yaml"}

Key = tuple[str, str]
Metrics = dict[str, float]


@dataclass(frozen=True)
class CampaignPoint:
    """One play run of the campaign: its result file's slug, its play, its variables, and the comparison key it fills."""

    slug: str
    play: str
    vars: dict[str, str]
    series: str
    x: str
    wave: int = 1


def points(figure: str) -> list[CampaignPoint]:
    """The campaign's runs of `figure`, in the order the scripts run them."""
    out: list[CampaignPoint] = []
    if figure == "vr":
        for backend in VR_BACKENDS:
            for f in VR_F:
                for load in VR_LOADS:
                    out.append(
                        CampaignPoint(
                            f"vr-{backend}-f{f}-l{load}",
                            PLAY["vr"],
                            {
                                "backend": backend,
                                "f": str(f),
                                "load": str(load),
                                "requests": VR_REQUESTS[backend],
                                "retransmit_ms": "10",
                                "clients": "1",
                            },
                            f"{backend} f={f}",
                            str(load),
                        )
                    )
    elif figure == "fd":
        for x in FD_X_US:
            for example, backend, wave, offset in FD_SERIES:
                out.append(
                    CampaignPoint(
                        f"fd-{example}-{backend}-{x}",
                        PLAY["fd"],
                        {
                            "backend": backend,
                            "hb_us": FD_HB_US,
                            "x_us": str(x),
                            "run_s": FD_RUN_S,
                            "fd_flags": FD_FLAGS[example],
                            "fp_node_count": "3",
                            "fp_node_offset": str(offset),
                        },
                        f"{example}/{backend}",
                        str(x),
                        wave,
                    )
                )
    elif figure == "registers":
        for series, binary, backend, mode, payload, procs, ipoib in REGISTER_SERIES:
            for get_pct in REGISTER_WORKLOADS:
                out.append(
                    CampaignPoint(
                        f"registers-{series}-{get_pct}-{payload}",
                        PLAY["registers"],
                        {
                            "binary": binary,
                            "backend": backend,
                            "ycsb_mode": mode,
                            "get_pct": get_pct,
                            "registers": "1",
                            "dist": "zipf",
                            "payload": payload,
                            "servers": "3",
                            "client_procs": procs,
                            "ops": REGISTER_OPS,
                            "warmup": "0",
                            "use_ipoib": ipoib,
                            "run_timeout": REGISTER_RUN_TIMEOUT,
                        },
                        f"{series}/{get_pct}/{payload}",
                        "g+u",
                    )
                )
    elif figure == "dsm":
        for series, backend, mode in DSM_SERIES:
            for n, writers, readers in DSM_SHAPES:
                out.append(
                    CampaignPoint(
                        f"dsm-{series}-n{n}-{writers}w{readers}r",
                        PLAY["dsm"],
                        {
                            "backend": backend,
                            "dsm_mode": mode,
                            "node_count": str(n),
                            "writers": str(writers),
                            "readers": str(readers),
                            "ops": DSM_OPS,
                            "run_timeout": DSM_RUN_TIMEOUT,
                        },
                        series,
                        f"n={n} {writers}w{readers}r",
                    )
                )
    else:
        raise ValueError(f"unknown figure {figure!r}: vr, fd, registers or dsm")
    return out


def keys(figure: str, state: str | None = None) -> list[Key]:
    """The comparison keys the campaign fills: a register run its two kinds, a sweep run its two roles, a detector run its state's series."""
    out: list[Key] = []
    for p in points(figure):
        if figure == "registers":
            out += [(p.series, "g"), (p.series, "u")]
        elif figure == "dsm":
            out += [(p.series, f"{p.x} w"), (p.series, f"{p.x} r")]
        elif figure == "fd":
            out.append((f"{p.series}/{state or 'stock'}", p.x))
        else:
            out.append((p.series, p.x))
    return out


# --- the tree's results ---------------------------------------------------------------------------------------------


def _f(value: str) -> float:
    return float(value)


def _percentiles(values: list[float]) -> Metrics:
    """p50 and p99 by nearest rank over the sorted values (the paper's quantile file is read the same way)."""
    if not values:
        return {}
    ordered = sorted(values)

    def rank(quantile: float) -> float:
        return ordered[max(0, math.ceil(quantile * len(ordered)) - 1)]

    return {"p50_us": rank(0.50), "p99_us": rank(0.99)}


def _mean_of(rows: list[dict[str, str]], fields: Iterable[str]) -> Metrics:
    return {f: statistics.fmean(_f(r[f]) for r in rows) for f in fields}


def _fd_state(variables: dict[str, str]) -> str:
    return "tuned" if variables.get("fd_isolation") == "high" else "stock"


def _fd_example(flags: str) -> str:
    return "ukharon_fp" if "ring" in flags else "fide_mcast_fp"


def _register_series(variables: dict[str, str]) -> str:
    backend = variables["backend"]
    return f"{backend}_classic" if variables.get("binary") == "abd_classic" else f"{backend}_{variables['ycsb_mode']}"


def _tag_vr_lines(data: dict) -> list[dict[str, str]]:
    """The VR-RESULT lines from the VR result file of the paper's tag, parsed into fields.

    The file is the record of the tag's own play. It holds the client's stdout lines by host in `client_stdouts`, or
    one client's in `client_stdout` as a list or its repr."""
    import ast

    stdouts = data.get("client_stdouts")
    hosts: list[list[str]] = list(stdouts.values()) if isinstance(stdouts, dict) else []
    if not hosts:
        raw = data.get("client_stdout", [])
        if isinstance(raw, str):
            raw = ast.literal_eval(raw) if raw.startswith("[") else raw.splitlines()
        hosts = [list(raw)]
    lines: list[dict[str, str]] = []
    for host_lines in hosts:
        for line in host_lines:
            if isinstance(line, str) and line.startswith("VR-RESULT "):
                lines.append(dict(word.split("=", 1) for word in line.split()[1:] if "=" in word))
    return lines


def _is_tag_vr(data: dict) -> bool:
    """Whether a result file is the VR record of the paper's tag (`vr.sh --tree tag` runs the tag's own play)."""
    return (
        "run" not in data
        and data.get("system") == "commpass"
        and "variant" in data
        and ("client_stdouts" in data or "client_stdout" in data)
    )


def load_results(figure: str, directory: Path) -> dict[Key, Metrics]:
    """Every result file of the play of `figure` under `directory`, read into the comparison's points.

    A VR file of the paper's tag (the record of its own play, `vr.sh --tree tag`) is read through its client's
    VR-RESULT lines."""
    out: dict[Key, Metrics] = {}
    for path in sorted(Path(directory).glob("*.json")):
        data = json.loads(path.read_text())
        if figure == "vr" and _is_tag_vr(data):
            lines = _tag_vr_lines(data)
            if lines:
                out[(f"{data['variant']} f={data['f']}", str(data["load"]))] = {
                    "throughput_ops": sum(_f(item["throughput_ops"]) for item in lines),
                    "p50_us": statistics.fmean(_f(item["p50_us"]) for item in lines),
                    "p99_us": statistics.fmean(_f(item["p99_us"]) for item in lines),
                }
            continue
        run = data["run"]
        if run["play"] != PLAY[figure]:
            continue
        variables: dict[str, str] = run["variables"]
        records = data["records"]
        if figure == "vr":
            lines = [r["fields"] for r in records if r["prefix"] == "VR-RESULT"]
            if lines:
                out[(f"{variables['backend']} f={variables['f']}", variables["load"])] = {
                    "throughput_ops": sum(_f(item["throughput_ops"]) for item in lines),
                    "p50_us": statistics.fmean(_f(item["p50_us"]) for item in lines),
                    "p99_us": statistics.fmean(_f(item["p99_us"]) for item in lines),
                }
        elif figure == "fd":
            # The paper's statistic: the false positives of every monitor over the run's minutes and the total links.
            # That is a mean per link over the nodes, not the median of the nodes' rates: one noisy node counts.
            config_links = {r["host"]: r["fields"].get("links") for r in records if r["prefix"] == "FD-CONFIG"}
            total_fp = 0.0
            total_links = 0.0
            minutes = 0.0
            for r in records:
                if r["prefix"] == "FD-FP-SUMMARY":
                    total_fp += _f(r["fields"]["fp"])
                    total_links += _f(r["fields"].get("links") or config_links.get(r["host"]) or "1")
                    minutes = max(minutes, _f(r["fields"]["elapsed_s"]) / 60)
            if total_links > 0 and minutes > 0:
                out[
                    (
                        f"{_fd_example(variables['fd_flags'])}/{variables['backend']}/{_fd_state(variables)}",
                        variables["x_us"],
                    )
                ] = {"fp_per_min_per_link": total_fp / minutes / total_links}
        elif figure == "dsm":
            series = f"{variables['backend']}_{variables['dsm_mode']}"
            shape = f"n={variables['node_count']} {variables['writers']}w{variables['readers']}r"
            for role in ("w", "r"):
                rows = [r["fields"] for r in records if r["prefix"] == "DSM-RESULT" and r["fields"].get("role") == role]
                if rows:
                    out[(series, f"{shape} {role}")] = _mean_of(rows, ("thr_ops_s", "p50_us", "p99_us"))
        elif figure == "registers":
            series = f"{_register_series(variables)}/{variables['get_pct']}/{variables['payload']}"
            samples: dict[str, list[float]] = {"g": [], "u": []}
            dumps = path.with_name(path.stem + ".dumps")
            for dump in sorted(dumps.rglob("*.csv")) if dumps.is_dir() else []:
                with dump.open() as handle:
                    for row in csv.DictReader(handle):
                        samples.setdefault(row["kind"], []).append(_f(row["us"]))
            for kind, values in samples.items():
                if values:
                    out[(series, kind)] = _percentiles(values)
    return out


# --- the node sweep on the tree and the paper's tag -----------------------------------------------------------------


def _dsm_point(path: Path) -> tuple[str, str] | None:
    """(series, shape) from a sweep result's file name, `dsm-<series>-n<n>-<w>w<r>r.json`; None for another file."""
    m = re.fullmatch(r"dsm-([a-z]+_[a-z]+)-n(\d+)-(\d+)w(\d+)r", path.stem)
    return (m.group(1), f"n={m.group(2)} {m.group(3)}w{m.group(4)}r") if m else None


def _dsm_role_rows(records: list[dict[str, str]], role: str) -> list[dict[str, str]]:
    return [r for r in records if r.get("role") == role]


def load_tag_results(directory: Path) -> dict[Key, Metrics]:
    """The sweep results of the paper's tag under `directory`, per role the mean over the nodes.

    A file is the record of the tag's own play: `system: commpass-dsm` and a map of each active node's DSM-RESULT
    lines. The file's name gives the point, as for the tree's files.

    Raises ValueError naming the file when the record is not the tag's or carries no role count. Raises ValueError
    naming the file, the role and the count when a role is short of its nodes."""
    out: dict[Key, Metrics] = {}
    for path in sorted(Path(directory).glob("dsm-*.json")):
        point = _dsm_point(path)
        if point is None:
            print(
                f"sweep: {path.name} is not a sweep point's file (dsm-<series>-n<n>-<w>w<r>r.json): skipped",
                file=sys.stderr,
            )
            continue
        data = json.loads(path.read_text())
        if data.get("system") != "commpass-dsm":
            raise ValueError(f"{path.name}: not the tag's record (system={data.get('system')!r})")
        for key in ("writers", "readers"):
            if key not in data:
                raise ValueError(f"{path.name} (tag): the record carries no {key}")
        lines: list[str] = []
        for value in (data.get("results") or {}).values():
            lines.extend(
                v
                for v in (value if isinstance(value, list) else [value])
                if isinstance(v, str) and v.startswith("DSM-RESULT")
            )
        records = [dict(token.split("=", 1) for token in line.split()[1:] if "=" in token) for line in lines]
        series, shape = point
        for role, expected in (("w", int(data["writers"])), ("r", int(data["readers"]))):
            rows = _dsm_role_rows(records, role)
            if len(rows) != expected:
                raise ValueError(f"{path.name} (tag): role {role} has {len(rows)} of {expected} results")
            out[(series, f"{shape} {role}")] = _mean_of(rows, ("thr_ops_s", "p50_us", "p99_us"))
    return out


def load_tree_sweep(directory: Path) -> dict[Key, Metrics]:
    """The tree's sweep results in the run role's schema, each role checked against its node count.

    A point short of a role's nodes is a re-run, not a mean over fewer. Raises ValueError naming the file, the role
    and the count."""
    for path in sorted(Path(directory).glob("dsm-*.json")):
        data = json.loads(path.read_text())
        variables = data["run"]["variables"]
        records = [r["fields"] for r in data["records"] if r["prefix"] == "DSM-RESULT"]
        for role, expected in (("w", int(variables["writers"])), ("r", int(variables["readers"]))):
            if len(_dsm_role_rows(records, role)) != expected:
                raise ValueError(
                    f"{path.name} (tree): role {role} has {len(_dsm_role_rows(records, role))} of {expected} results"
                )
    return load_results("dsm", directory)


def sweep_fabrics(directory: Path) -> set[str]:
    """The fabrics the sweep results under `directory` name: what the table's header says the tree's rows ran on.

    The name is `fabric=` on the DSM-RESULT lines. The tag's record names none."""
    out: set[str] = set()
    for path in sorted(Path(directory).glob("dsm-*.json")):
        data = json.loads(path.read_text())
        if "records" in data:
            for r in data["records"]:
                if r["prefix"] == "DSM-RESULT" and r["fields"].get("fabric"):
                    out.add(r["fields"]["fabric"])
    return out


def sweep_rows(tag_dir: Path, tree_dir: Path) -> list[Row]:
    """The sweep table's rows: the tree beside the tag at every point both hold, the tag as "the paper"."""
    tag = load_tag_results(tag_dir)
    tree = load_tree_sweep(tree_dir)
    shared = sorted(set(tag) & set(tree), key=lambda k: (k[0], k[1]))
    return compare(tree, tag, shared, "shape")


def undeclared_variables(play: Path, variables: dict[str, str]) -> list[str]:
    """The point variables the play's first `vars:` block does not declare (the tag's play predates some): refused
    by name rather than passed into a play that would silently ignore them."""
    text = play.read_text()
    m = re.search(r"^\s*vars:\s*\n((?:\s+[A-Za-z_]+:.*\n|\s*#.*\n)+)", text, re.M)
    declared = set(re.findall(r"^\s+([A-Za-z_]+):", m.group(1), re.M)) if m else set()
    return [v for v in variables if v not in declared]


# --- the paper's series ---------------------------------------------------------------------------------------------

FD_PAPER_FILES = {
    "results_ukfp_untuned.csv": "stock",
    "results_ukfp_tuned.csv": "tuned",
    "results_untuned.csv": "stock",
    "results_tuned.csv": "tuned",
}


def paper_series(figure: str, path: Path) -> dict[Key, Metrics]:
    """The paper's series of `figure` from its data: a file for vr and dsm, the data directory for fd and registers."""
    path = Path(path)
    out: dict[Key, Metrics] = {}
    if figure == "vr":
        with path.open() as handle:
            for row in csv.DictReader(handle):
                if row["system"] == "commpass":
                    out[(f"{row['variant']} f={row['f']}", row["load"])] = {
                        k: _f(row[k]) for k in ("throughput_ops", "p50_us", "p99_us")
                    }
    elif figure == "fd":
        for name, state in FD_PAPER_FILES.items():
            with (path / name).open() as handle:
                for row in csv.DictReader(handle):
                    if row["hb_us"] == FD_HB_US:
                        out[(f"{row['example']}/{row['backend']}/{state}", row["x_us"])] = {
                            "fp_per_min_per_link": _f(row["fp_per_min_per_link"])
                        }
    elif figure == "registers":
        grouped: dict[Key, list[float]] = {}
        with (path / "samples_q.csv").open() as handle:
            for row in csv.DictReader(handle):
                if row["registers"] == "1":
                    grouped.setdefault((f"{row['series']}/{row['get_pct']}/{row['payload']}", row["kind"]), []).append(
                        _f(row["us"])
                    )
        out = {key: _percentiles(values) for key, values in grouped.items()}
    elif figure == "dsm":
        rows_by: dict[Key, list[dict[str, str]]] = {}
        with path.open() as handle:
            for row in csv.DictReader(handle):
                rows_by.setdefault(
                    (row["series"], f"n={row['n']} {row['writers']}w{row['readers']}r {row['role']}"), []
                ).append(row)
        out = {key: _mean_of(rows, ("thr_ops_s", "p50_us", "p99_us")) for key, rows in rows_by.items()}
    else:
        raise ValueError(f"unknown figure {figure!r}")
    return out


# --- the comparison -------------------------------------------------------------------------------------------------


@dataclass(frozen=True)
class Row:
    """One metric at one point: the paper's value, the tree's, the difference and whether it is over the bound."""

    series: str
    x: str
    metric: str
    theirs: float
    ours: float
    delta_pct: float | None  # None when the paper's value is 0
    over_bound: bool


def _over(metric: str, ours: float, theirs: float) -> bool:
    if theirs == 0:
        return ours > 0 and metric not in HIGHER_IS_BETTER
    if metric in HIGHER_IS_BETTER:
        return ours < theirs * (1 - BOUND_PCT / 100)
    return ours > theirs * (1 + BOUND_PCT / 100)


def compare(
    ours: dict[Key, Metrics], theirs: dict[Key, Metrics], campaign: list[Key], x_name: str = "point"
) -> list[Row]:
    """Every campaign point's metrics, the tree beside the paper. \\raises ValueError naming a point either side lacks"""
    rows: list[Row] = []
    for series, x in campaign:
        if (series, x) not in ours:
            raise ValueError(f"{series} {x_name}={x}: no result")
        if (series, x) not in theirs:
            raise ValueError(f"{series} {x_name}={x}: not in the paper's series")
        mine, paper = ours[(series, x)], theirs[(series, x)]
        for metric in paper:
            if metric not in mine:
                raise ValueError(f"{series} {x_name}={x}: no {metric} in the result")
            delta = None if paper[metric] == 0 else (mine[metric] - paper[metric]) / paper[metric] * 100
            rows.append(
                Row(series, x, metric, paper[metric], mine[metric], delta, _over(metric, mine[metric], paper[metric]))
            )
    return rows


_PAGE_ROW = re.compile(
    r"^\|\s*(?P<series>[^|]+?)\s*\|\s*(?P<x>[^|]+?)\s*\|\s*(?P<metric>[^|]+?)\s*\|\s*(?P<paper>[^|]+?)\s*\|\s*(?P<tree>[^|]+?)\s*\|"
)


def close_series(page: Path, column: str = "tree") -> dict[Key, Metrics]:
    """The previous close as a series: one column of its page's tables (`baselines/parity-figures.md`), by point and metric.

    `column` "tree" reads the tree's column. The figures are then compared with the previous close, one tree of the
    overhaul against another under the same bound, not with the paper's data. `column` "paper" reads the paper column: the tag
    on the hosts of the time. That is the reference for a run of the tag on the hosts of today. When the hosts changed
    between two closes, the tag beside the tree says what the hosts moved. A row whose cell is not a number (a header,
    a flagged point) is skipped."""
    out: dict[Key, Metrics] = {}
    for line in page.read_text().splitlines():
        m = _PAGE_ROW.match(line)
        if m is None or m.group("series") == "series":
            continue
        try:
            value = float(m.group(column).replace(",", ""))
        except ValueError:
            continue
        out.setdefault((m.group("series"), m.group("x")), {})[m.group("metric")] = value
    return out


RESULT_PREFIX = {
    "vr.yaml": "VR-RESULT",
    "ukharon_fp.yaml": "FD-FP-SUMMARY",  # the detectors' figure: the false-positive play
    "ukharon.yaml": "FD-CONFIG",  # the kill play's own enforced record
    "dsm.yaml": "DSM-RESULT",
    "abd_ycsb.yaml": "DSM-RESULT",
    "primitives.yaml": "PRIM-DONE",
}


def complete(path: Path) -> bool:
    """Whether a point's result file carries the record its play prints (`RESULT_PREFIX` by `run.play`).

    The resumable runners take this as done. A file's existence is not enough: a run that collides with a deploy leaves
    the client's banner alone, rc 143. Such a file must not read as done."""
    try:
        data = json.loads(path.read_text())
    except (OSError, ValueError):
        return False
    if _is_tag_vr(data):
        return bool(_tag_vr_lines(data))  # the tag's VR record: the client's line
    if data.get("system") == "commpass-dsm":
        return "writers" in data and "readers" in data  # the tag's sweep record (load_tag_results reads it)
    prefix = RESULT_PREFIX.get(data.get("run", {}).get("play", ""))
    return prefix is not None and any(r.get("prefix") == prefix for r in data.get("records", []))


def beside(figure: str, page: Path, points: list[Key], runs: list[tuple[str, Path]]) -> str:
    """One table at `points`: the page's paper and tree columns, then one column per run directory.

    The page's columns are the tag and the tree on the hosts of the time. The run columns come from the result files:
    the tag, the before tree and the previous close on the hosts of today, beside the tree. A run without the point
    reads `—`."""
    paper, close = close_series(page, "paper"), close_series(page, "tree")
    loaded = [(label, load_results(figure, directory)) for label, directory in runs]
    header = (
        f"| series | {X_NAME[figure]} | metric | paper | parity close | "
        + " | ".join(label for label, _ in runs)
        + " |"
    )
    lines = [header, "|" + "---|" * (5 + len(runs))]
    for key in points:
        metrics = sorted(
            set(close.get(key, {})) | set(paper.get(key, {})) | {m for _, got in loaded for m in got.get(key, {})}
        )
        for metric in metrics:
            cells = [_cell(paper.get(key, {}).get(metric)), _cell(close.get(key, {}).get(metric))] + [
                _cell(got.get(key, {}).get(metric)) for _, got in loaded
            ]
            lines.append(f"| {key[0]} | {key[1]} | {metric} | " + " | ".join(cells) + " |")
    return "\n".join(lines) + "\n"


def _cell(value: float | None) -> str:
    return "—" if value is None else f"{value:.1f}"


def render(rows: list[Row], figure: str) -> str:
    """The page's table for `figure` and the count of rows over the bound."""
    lines = [
        f"| series | {X_NAME.get(figure, 'point')} | metric | paper | tree | Δ % | within |",
        "|---|---|---|---|---|---|---|",
    ]
    for r in rows:
        delta = "∞" if r.delta_pct is None and r.ours > 0 else ("0" if r.delta_pct is None else f"{r.delta_pct:+.1f} %")
        lines.append(
            f"| {r.series} | {r.x} | {r.metric} | {r.theirs:.1f} | {r.ours:.1f} | {delta} | {'over' if r.over_bound else 'yes'} |"
        )
    over = sum(1 for r in rows if r.over_bound)
    lines.append("")
    lines.append(f"{over} of {len(rows)} over the bound.")
    return "\n".join(lines) + "\n"


# --- the command line -----------------------------------------------------------------------------------------------


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="the figures' points and their comparison with the paper's series")
    sub = parser.add_subparsers(dest="command", required=True)
    p = sub.add_parser("points", help="the campaign's runs, tab-separated: slug, play, variables (JSON), x, wave")
    p.add_argument("figure", choices=sorted(X_NAME))
    g = sub.add_parser("page", help="the comparison table of a figure's results with the paper's series")
    g.add_argument("figure", choices=sorted(X_NAME))
    g.add_argument(
        "results", type=Path, help="the directory of the role's result files (the register dumps beside them)"
    )
    g.add_argument("paper", type=Path, help="the paper's data: a file (vr, dsm) or a data directory (fd, registers)")
    g.add_argument("--state", choices=["stock", "tuned"], default=None, help="fd: the state the results were run in")
    t = sub.add_parser(
        "sweep-table",
        help="the node sweep on the tree beside the paper's tag deployed beside it",
    )
    t.add_argument("tag", type=Path, help="the tag's result files (its play's own record)")
    t.add_argument("tree", type=Path, help="the tree's result files (the run role's schema)")
    k = sub.add_parser(
        "compare-close",
        help="the figure's results against parity's close, read from its page's tree column",
    )
    k.add_argument("figure", choices=sorted(X_NAME))
    k.add_argument("results", type=Path, help="the directory of the role's result files")
    k.add_argument("page", type=Path, help="parity's figures page (baselines/parity-figures.md)")
    k.add_argument("--state", choices=["stock", "tuned"], default=None, help="fd: the state the results were run in")
    k.add_argument(
        "--only",
        default=None,
        help="the points `series:x,series:x` instead of the campaign's grid (a second pass, the tag's run)",
    )
    k.add_argument(
        "--against",
        choices=["close", "paper"],
        default="close",
        help="the page's column the results are compared with: parity's close (tree) or the paper's (the tag's run on the hosts of today against its own numbers)",
    )
    b = sub.add_parser(
        "beside",
        help="one table at the named points: the page's paper and tree columns, then one column per run directory (label=dir)",
    )
    b.add_argument("figure", choices=sorted(X_NAME))
    b.add_argument("page", type=Path, help="parity's figures page (baselines/parity-figures.md)")
    b.add_argument("--only", required=True, help="the points `series:x,series:x`")
    b.add_argument("runs", nargs="+", help="label=directory, one per column")
    d = sub.add_parser(
        "complete", help="exit 0 when a point's result file carries its play's record (the runners' done check)"
    )
    d.add_argument("result", type=Path)
    c = sub.add_parser("tag-check", help="refuse, by name, a point variable the tag's play does not declare")
    c.add_argument("play", type=Path)
    c.add_argument("variables", help="the point's variables as JSON")
    args = parser.parse_args(argv)
    if args.command == "points":
        for pt in points(args.figure):
            print("\t".join([pt.slug, pt.play, json.dumps(pt.vars), pt.x, str(pt.wave)]))
        return 0
    if args.command == "sweep-table":
        rows = sweep_rows(args.tag, args.tree)
        fabrics = sweep_fabrics(args.tree)
        sys.stdout.write(
            f"The tree's rows name the fabric: {', '.join(sorted(fabrics)) if fabrics else 'none (an older tree)'}; the tag's record names none.\n\n"
        )
        sys.stdout.write(render(rows, "dsm").replace("| paper |", "| tag |"))
        return 0
    if args.command == "complete":
        return 0 if complete(args.result) else 1
    if args.command == "beside":
        named = [tuple(point.split(":", 1)) for point in args.only.split(",")]
        runs = [(spec.split("=", 1)[0], Path(spec.split("=", 1)[1])) for spec in args.runs]
        sys.stdout.write(beside(args.figure, args.page, named, runs))  # type: ignore[arg-type]
        return 0
    if args.command == "tag-check":
        missing = undeclared_variables(args.play, json.loads(args.variables))
        if missing:
            print(f"the tag's play {args.play} does not declare: {', '.join(missing)}", file=sys.stderr)
            return 2
        return 0
    if args.command == "compare-close":
        state = args.state if args.figure == "fd" else None
        campaign = (
            [tuple(point.split(":", 1)) for point in args.only.split(",")] if args.only else keys(args.figure, state)
        )
        column = "tree" if args.against == "close" else "paper"
        rows = compare(
            load_results(args.figure, args.results), close_series(args.page, column), campaign, X_NAME[args.figure]
        )  # type: ignore[arg-type]
        text = render(rows, args.figure)
        sys.stdout.write(text.replace("| paper |", "| parity close |") if column == "tree" else text)
        return 0
    state = args.state if args.figure == "fd" else None
    rows = compare(
        load_results(args.figure, args.results),
        paper_series(args.figure, args.paper),
        keys(args.figure, state),
        X_NAME[args.figure],
    )
    sys.stdout.write(render(rows, args.figure))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
