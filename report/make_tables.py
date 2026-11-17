#!/usr/bin/env python3
"""The tables and figures of the report, from the CSV of `analysis/adp/campaign.py table`.

Usage: make_tables.py <csv> [<csv> ...]

For every preset in the CSVs (`local`, `groupl-xl170`, `groupl-r320`) it writes, under report/generated/:

- `<preset>-unloaded.tex`: the median and 99th percentile at one operation in flight, by member count and workload;
- `<preset>-peak.tex`: the peak throughput of each curve, with the median and the 99th percentile at the peak;
- `<preset>-counters.tex`: the protocol's counters at the most loaded point of each curve;

and under report/figures/ the figures of `campaign.py plot` (`adp-<preset>-<reads>.pdf`, `adp-<preset>-unloaded.pdf`).
It also turns the saved outputs of the local scripts, `report/generated/local-{abd-comparison,contention,ablation}.txt`,
into tables of the same names. The report includes each file when it exists.
"""

from __future__ import annotations

import argparse
import csv
import math
import sys
from collections import defaultdict
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "analysis" / "adp"))
import campaign  # noqa: E402

GENERATED = HERE / "generated"
FIGURES = HERE / "figures"
DP_RUNS = 3  # the runs of each point of analysis/dp/compare.sh
SERIES_NAMES = {"udp": "UDP", "afxdp": "AF\\_XDP", "rdma": "RDMA (RoCE)", "rdma_ib": "RDMA (IB)"}
WORKLOAD_ORDER = ["read", "write", "mixed"]


def number(text: str, digits: int = 1) -> str:
    """A cell: the value with `digits` decimals, or a dash for a missing one."""
    value = float(text)
    if math.isnan(value):
        return "--"
    return f"{value:.{digits}f}"


def curves(rows: list[dict[str, str]]) -> dict[tuple[str, str, int, str], list[dict[str, str]]]:
    """The rows by curve: (series, reads, member count, workload)."""
    grouped: dict[tuple[str, str, int, str], list[dict[str, str]]] = defaultdict(list)
    for row in rows:
        grouped[(row["series"], row["reads"], int(row["servers"]), row["workload"])].append(row)
    return grouped


def ordered_keys(grouped: dict) -> list[tuple[str, str, int, str]]:
    """The curves in the report's order: series, read path, member count, workload."""
    series_order = list(campaign.SERIES_STYLE)
    return sorted(
        grouped,
        key=lambda key: (series_order.index(key[0]), key[1], key[2], WORKLOAD_ORDER.index(key[3])),
    )


def write_unloaded(preset: str, grouped: dict, target: Path) -> None:
    """The unloaded latency table."""
    lines = [
        "\\begin{tabular}{@{}llr" + "rr" * 3 + "@{}}",
        "\\toprule",
        " & & & \\multicolumn{2}{c}{read} & \\multicolumn{2}{c}{write} & \\multicolumn{2}{c}{mixed} \\\\",
        "\\cmidrule(lr){4-5}\\cmidrule(lr){6-7}\\cmidrule(lr){8-9}",
        "Backend & Reads & $n$ & p50 & p99 & p50 & p99 & p50 & p99 \\\\",
        "\\midrule",
    ]
    seen = sorted(
        {(key[0], key[1], key[2]) for key in grouped},
        key=lambda key: (list(campaign.SERIES_STYLE).index(key[0]), key[1], key[2]),
    )
    for series, reads, servers in seen:
        cells = []
        for workload in WORKLOAD_ORDER:
            rows = [row for row in grouped.get((series, reads, servers, workload), []) if row["offered"] == "1"]
            if rows:
                cells += [number(rows[0]["p50_us"]), number(rows[0]["p99_us"])]
            else:
                cells += ["--", "--"]
        lines.append(f"{SERIES_NAMES.get(series, series)} & {reads} & {servers} & " + " & ".join(cells) + " \\\\")
    lines += ["\\bottomrule", "\\end{tabular}"]
    target.write_text("\n".join(lines) + "\n")


def write_peak(preset: str, grouped: dict, target: Path) -> None:
    """The peak throughput table: per curve, the point of highest throughput."""
    lines = [
        "\\begin{tabular}{@{}llrlrrrr@{}}",
        "\\toprule",
        "Backend & Reads & $n$ & Workload & Peak (kops/s) & At load & p50 (µs) & p99 (µs) \\\\",
        "\\midrule",
    ]
    previous = None
    for key in ordered_keys(grouped):
        series, reads, servers, workload = key
        best = max(grouped[key], key=lambda row: float(row["throughput_ops"]))
        if previous is not None and previous != (series, reads, servers):
            lines.append("\\addlinespace[2pt]")
        previous = (series, reads, servers)
        load = f"{best['clients']}$\\times${best['outstanding']}"
        lines.append(
            f"{SERIES_NAMES.get(series, series)} & {reads} & {servers} & {workload} & "
            f"{float(best['throughput_ops']) / 1000:.1f} & {load} & {number(best['p50_us'])} & {number(best['p99_us'])} \\\\"
        )
    lines += ["\\bottomrule", "\\end{tabular}"]
    target.write_text("\n".join(lines) + "\n")


def write_counters(preset: str, grouped: dict, target: Path) -> None:
    """The protocol's counters at the most loaded point of each curve."""
    lines = [
        "\\begin{tabular}{@{}llrlrrrr@{}}",
        "\\toprule",
        "Backend & Reads & $n$ & Workload & Load & Rounds/op & Refreshes/op & Aborts/op \\\\",
        "\\midrule",
    ]
    for key in ordered_keys(grouped):
        series, reads, servers, workload = key
        top = max(grouped[key], key=lambda row: (int(row["offered"]), int(row["clients"])))
        load = f"{top['clients']}$\\times${top['outstanding']}"
        lines.append(
            f"{SERIES_NAMES.get(series, series)} & {reads} & {servers} & {workload} & {load} & "
            f"{number(top['rounds_per_op'], 2)} & {number(top.get('refreshes_per_op', '0'), 2)} & "
            f"{number(top['aborts_per_op'], 2)} \\\\"
        )
    lines += ["\\bottomrule", "\\end{tabular}"]
    target.write_text("\n".join(lines) + "\n")


def fields_of(line: str) -> dict[str, str]:
    """The `key=value` words of a record line."""
    return dict(word.split("=", 1) for word in line.split() if "=" in word)


def median(values: list[float]) -> float:
    """The median of a short list (the mean of the middle two for an even count)."""
    ordered = sorted(values)
    middle = len(ordered) // 2
    if len(ordered) % 2:
        return ordered[middle]
    return (ordered[middle - 1] + ordered[middle]) / 2


def spread(values: list[float], digits: int = 1) -> str:
    """A cell of repeated runs: the median, then the range in parentheses when the runs differ."""
    low, mid, high = min(values), median(values), max(values)
    if f"{low:.{digits}f}" == f"{high:.{digits}f}":
        return f"{mid:.{digits}f}"
    return f"{mid:.{digits}f} {{\\scriptsize ({low:.{digits}f}--{high:.{digits}f})}}"


def write_abd_comparison(source: Path, target: Path) -> None:
    """The unloaded comparison with the CAS-ABD of the repository, from the lines `compare_abd.sh` printed.

    Each (protocol, workload) ran several times: a cell is the median of the runs and their range."""
    names = {"abd": "CAS-ABD (\\code{abd\\_ycsb})", "adp-ranked": "ADP, ranked read", "adp-fast": "ADP, fast read"}
    runs: dict[tuple[str, str], list[dict[str, str]]] = defaultdict(list)
    for raw in source.read_text().splitlines():
        if ": " not in raw:
            continue
        head, record = raw.split(": ", 1)
        words = dict(word.split("=", 1) for word in head.split()[1:])
        runs[(head.split()[0], words["pct"])].append(fields_of(record))
    lines = [
        "\\begin{tabular}{@{}llrrrr@{}}",
        "\\toprule",
        "Workload & Protocol & Rounds/op & p50 (µs) & p99 (µs) & kops/s \\\\",
        "\\midrule",
    ]
    workloads = {"100": "read", "0": "write", "50": "mixed"}
    for percent in ("100", "0", "50"):
        if percent != "100":
            lines.append("\\addlinespace[2pt]")
        for protocol in ("abd", "adp-ranked", "adp-fast"):
            records = runs.get((protocol, percent))
            if not records:
                continue
            rounds = spread([float(r["rounds_per_op"]) for r in records], 2) if "rounds_per_op" in records[0] else "--"
            lines.append(
                f"{workloads[percent]} & {names[protocol]} & {rounds} & "
                f"{spread([float(r['p50_us']) for r in records])} & {spread([float(r['p99_us']) for r in records])} & "
                f"{spread([float(r['thr_ops_s']) / 1000 for r in records])} \\\\"
            )
    lines += ["\\bottomrule", "\\end{tabular}"]
    target.write_text("\n".join(lines) + "\n")


def write_contention(source: Path, target: Path) -> None:
    """The high-contention runs, from the output of `contention.sh`: one row per client of each run.

    The two clients are kept apart, since they need not be served alike, and the slowest operation is shown."""
    runs: list[tuple[str, str, list[dict[str, str]]]] = []
    for raw in source.read_text().splitlines():
        if raw.startswith("== "):
            reads, repetition = raw[3:].split()
            runs.append((reads, repetition, []))
        elif raw.startswith("ADP-RESULT") and runs:
            runs[-1][2].append(fields_of(raw))
    lines = [
        "\\begin{tabular}{@{}lrlrrrrrrr@{}}",
        "\\toprule",
        "Reads & Run & Client & Aborts/op & Refreshes/op & Rounds/op & kops/s & read p50 & write p99 & max (ms) \\\\",
        "\\midrule",
    ]
    previous = None
    for reads, repetition, records in runs:
        if not records:
            continue
        if previous is not None and previous != reads:
            lines.append("\\addlinespace[2pt]")
        previous = reads
        for record in sorted(records, key=lambda record: record["node"]):
            maximum = float(record["max_us"]) / 1000 if "max_us" in record else math.nan
            lines.append(
                f"{reads} & {repetition} & {record['node']} & {record['aborts_per_op']} & {record['refreshes_per_op']} & "
                f"{float(record['rounds_per_op']):.2f} & {float(record['thr_ops_s']) / 1000:.1f} & "
                f"{float(record['get_p50_us']):.1f} & {float(record['upd_p99_us']):.1f} & {maximum:.1f} \\\\"
            )
    lines += ["\\bottomrule", "\\end{tabular}"]
    target.write_text("\n".join(lines) + "\n")


def write_ablation(source: Path, target: Path) -> None:
    """The ablation of the refresh, the catch-up and the landing prediction, from the tables the ablation run printed.

    Each variant ran several times: a cell is the median of the runs, with their range for the throughput and p50."""
    names = {
        "final": "final",
        "norefresh": "no refresh",
        "nocatchup": "no catch-up",
        "noprediction": "no landing prediction",
    }
    cells: dict[tuple[str, str], list[list[str]]] = defaultdict(list)
    order: list[tuple[str, str]] = []
    variant = ""
    for raw in source.read_text().splitlines():
        if raw.startswith("== "):
            variant = raw[3:].split()[0]
            continue
        if raw.startswith("clients") or not raw.strip():
            continue
        words = raw.split(",")
        key = (variant, f"{words[0]}$\\times${words[1]}")
        if key not in order:
            order.append(key)
        cells[key].append(words)
    lines = [
        "\\begin{tabular}{@{}lrrrrrr@{}}",
        "\\toprule",
        "Variant & Load & kops/s & p50 (µs) & Aborts/op & Refreshes/op & Rounds/op \\\\",
        "\\midrule",
    ]
    previous = None
    for key in order:
        runs = cells[key]
        if previous is not None and previous != key[0]:
            lines.append("\\addlinespace[2pt]")
        previous = key[0]

        def column(index: int, runs: list[list[str]] = runs) -> list[float]:
            return [float(run[index]) for run in runs]

        lines.append(
            f"{names.get(key[0], key[0])} & {key[1]} & {spread([value / 1000 for value in column(3)])} & "
            f"{spread(column(4))} & {median(column(6)):.2f} & {median(column(7)):.2f} & {median(column(8)):.2f} \\\\"
        )
    lines += ["\\bottomrule", "\\end{tabular}"]
    target.write_text("\n".join(lines) + "\n")


def write_backends(source: Path, target: Path) -> None:
    """The backend runs, from the output of `backends.sh`: per backend and load, the protocol's counters over the runs.

    No throughput or latency: over veth pairs in one VM they say nothing of a backend's speed."""
    runs: dict[tuple[str, str], list[list[str]]] = defaultdict(list)
    order: list[tuple[str, str]] = []
    backend = ""
    for raw in source.read_text().splitlines():
        if raw.startswith("== "):
            words = raw[3:].split()
            backend = words[0] if len(words) == 2 and words[1].isdigit() else ""
            continue
        if not backend or raw.startswith("series") or not raw.strip():
            continue
        words = raw.split(",")
        key = (backend, f"{words[1]}$\\times${words[2]}")
        if key not in order:
            order.append(key)
        runs[key].append(words)
    names = {"udp": "UDP", "afxdp": "AF\\_XDP", "rdma": "RDMA"}
    lines = [
        "\\begin{tabular}{@{}llrrrrl@{}}",
        "\\toprule",
        "Backend & Load & Runs & Rounds/op & Refreshes/op & Aborts/op & Every client loaded \\\\",
        "\\midrule",
    ]
    previous = None
    for key in order:
        rows = runs[key]
        if previous is not None and previous != key[0]:
            lines.append("\\addlinespace[2pt]")
        previous = key[0]

        def column(index: int, rows: list[list[str]] = rows) -> list[float]:
            return [float(row[index]) for row in rows]

        loaded = "yes" if all(row[10] == "yes" for row in rows) else "no"
        lines.append(
            f"{names.get(key[0], key[0])} & {key[1]} & {len(rows)} & {spread(column(8), 2)} & {spread(column(7), 2)} & "
            f"{spread(column(6), 2)} & {loaded} \\\\"
        )
    lines += ["\\bottomrule", "\\end{tabular}"]
    target.write_text("\n".join(lines) + "\n")


def write_dp_comparison(source: Path, target: Path) -> None:
    """The bonus's comparison of Disk Paxos with Active Disk Paxos, from the output of `analysis/dp/compare.sh`.

    Per protocol and point: the counters and the percentiles averaged over the clients and the clients' summed
    throughput, each the median of the runs with their range."""
    runs: dict[tuple[str, str, str, str], list[list[dict[str, str]]]] = defaultdict(list)
    order: list[tuple[str, str, str, str]] = []
    current: tuple[str, str, str, str] | None = None
    for raw in source.read_text().splitlines():
        if raw.startswith("== "):
            words = raw[3:].split()
            fields = dict(word.split("=", 1) for word in words[1:])
            current = (words[0], fields["clients"], fields["outstanding"], fields["pct"])
            if current not in order:
                order.append(current)
            runs[current].append([])
        elif raw.startswith(("DP-RESULT", "ADP-RESULT")) and current is not None:
            runs[current][-1].append(fields_of(raw))
    names = {"dp": "DP", "adp": "ADP"}
    workloads = {"100": "read", "0": "write", "50": "mixed"}
    lines = [
        "\\begin{tabular}{@{}lllrrrrr@{}}",
        "\\toprule",
        "Load & Workload & Protocol & Rounds/op & Aborts/op & p50 (µs) & p99 (µs) & kops/s \\\\",
        "\\midrule",
    ]
    previous = None
    for key in sorted(
        order, key=lambda key: (int(key[1]) * int(key[2]), key[1], ["100", "0", "50"].index(key[3]), key[0] != "dp")
    ):
        protocol, clients, outstanding, percent = key
        complete = [records for records in runs[key] if len(records) == int(clients)]
        if len(complete) != len(runs[key]) or len(complete) != DP_RUNS:
            # The caption promises the median of three runs, each with a record per client.
            raise SystemExit(f"{source}: {key} has {len(complete)} complete run(s) of {len(runs[key])}, not {DP_RUNS}")
        group = (clients, outstanding, percent)
        if previous is not None and previous != group:
            lines.append("\\addlinespace[2pt]")
        previous = group

        def mean(field: str, complete: list[list[dict[str, str]]] = complete) -> list[float]:
            return [sum(float(record[field]) for record in records) / len(records) for records in complete]

        throughput = [sum(float(record["thr_ops_s"]) for record in records) / 1000 for records in complete]
        lines.append(
            f"{clients}$\\times${outstanding} & {workloads[percent]} & {names[protocol]} & "
            f"{spread(mean('rounds_per_op'), 2)} & {spread(mean('aborts_per_op'), 2)} & {spread(mean('p50_us'))} & "
            f"{spread(mean('p99_us'))} & {spread(throughput)} \\\\"
        )
    lines += ["\\bottomrule", "\\end{tabular}"]
    target.write_text("\n".join(lines) + "\n")


def main() -> int:
    """Write every table and figure the CSVs have the data for."""
    top = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    top.add_argument("csv", nargs="+")
    args = top.parse_args()

    rows: list[dict[str, str]] = []
    for path in args.csv:
        if not Path(path).exists():
            print(f"skipped {path}: no such file (a campaign not run yet)", file=sys.stderr)
            continue
        with Path(path).open(newline="") as handle:
            rows += list(csv.DictReader(handle))
    if not rows:
        print("no row in the CSVs", file=sys.stderr)
        return 1
    GENERATED.mkdir(exist_ok=True)
    FIGURES.mkdir(exist_ok=True)

    for preset in sorted({row["preset"] for row in rows}):
        mine = [row for row in rows if row["preset"] == preset]
        grouped = curves(mine)
        write_unloaded(preset, grouped, GENERATED / f"{preset}-unloaded.tex")
        write_peak(preset, grouped, GENERATED / f"{preset}-peak.tex")
        write_counters(preset, grouped, GENERATED / f"{preset}-counters.tex")
        print(f"wrote the tables of {preset}")

    for name, writer in (
        ("local-abd-comparison", write_abd_comparison),
        ("local-contention", write_contention),
        ("local-ablation", write_ablation),
        ("local-backends", write_backends),
        ("local-dp-comparison", write_dp_comparison),
    ):
        source = GENERATED / f"{name}.txt"
        if source.exists():
            writer(source, GENERATED / f"{name}.tex")
            print(f"wrote {name}.tex")

    merged = GENERATED / "all.csv"
    with merged.open("w", newline="") as handle:
        # The union of the columns, in order: a CSV of an older campaign may lack the newer ones.
        writer = csv.DictWriter(
            handle, fieldnames=list(dict.fromkeys(key for row in rows for key in row)), lineterminator="\n"
        )
        writer.writeheader()
        writer.writerows(rows)
    return campaign.main_with(["plot", str(merged), str(FIGURES)])


if __name__ == "__main__":
    sys.exit(main())
