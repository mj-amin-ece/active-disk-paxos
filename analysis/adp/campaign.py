#!/usr/bin/env python3
"""The benchmark campaign of the Active Disk Paxos register: the grid, its runs, the table and the figures.

One source of truth for the grid of the project (DS_PROJECT.md, "Benchmarks"):

- the backends udp, afxdp and rdma, plus rdma over the IPoIB plane on the r320 (`--ipoib`);
- 1, 3 and 5 member nodes in a 7-node cluster, so 6, 4 and 2 client nodes;
- the three workloads: only reads (`read`, get_pct 100), only writes of random values (`write`, 0) and the mix
  (`mixed`, 50);
- one load ladder per curve, in order of offered load. It starts with one client node at 1, 2, 4, 8 and 16 operations
  in flight. Then come 2, 3, ... client nodes at 16, and every client node at 32 and 64. The depth of the
  multi-client rungs is `--depth`: pick it at the knee of the one-client curve of the coarse pass.

Subcommands:

- `points`: print every run of the grid, one line each: the slug and the variables of the play.
- `run <preset>`: run the grid on a CloudLab preset through `just _play <preset> adp_ycsb.yaml`. Each point writes its
  result file to `<out>/<slug>.json` and fetches its latency dumps to `<out>/<slug>/`. A point whose result file is
  there already is skipped, so an interrupted campaign resumes. The coarse points of every curve run first: N 1, 4
  and the depth on one client, and the most client nodes at the depth and at 64. An experiment that expires midway
  then still has every curve. `--coarse` stops after them; `--dry-run` prints the commands instead.
  `--pin-core C` pins every process to core C (the play's `pin_core`). On a tuned tier the NIC interrupts are on
  CPU 0, and an unpinned UDP or AF_XDP process that the scheduler puts there makes the point bimodal. The pin is
  recorded in each result file, and a run refuses a directory whose results were taken under another pin.
- `table <out>...`: one CSV row per point, from the result files and the dumps. The throughput is the sum of the
  clients' throughputs; the percentiles are over every operation of every client's dump. The column `loaded` says
  whether every client was loading before any client's window opened, from the wall-clock fields of the records. A
  point where it is `no` is named on stderr: its clients did not measure under the point's whole load.
- `plot <csv> <dir>`: the figures, as PDF. Per preset there is the latency-throughput grid and the unloaded latency
  against the replica count. In the grid, rows are the workloads and columns the replica counts. Each backend is one
  curve, the median solid and the 99th percentile dashed.

The figures need matplotlib (`uv run --with matplotlib python3 analysis/adp/campaign.py plot ...`); the other
subcommands use the standard library alone.
"""

from __future__ import annotations

import argparse
import csv
import json
import math
import shlex
import signal
import subprocess
import sys
from collections.abc import Iterable
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import TextIO

ROOT = Path(__file__).resolve().parents[2]

BACKENDS = ["udp", "afxdp", "rdma"]
SERVERS = [1, 3, 5]
NODES = 7
WORKLOADS = {"read": 100, "write": 0, "mixed": 50}
OUTSTANDING = [1, 2, 4, 8, 16, 32, 64]
CLIENT_DEPTH = 16
REGISTERS = 1024
OPS = 50000
WARMUP = 5000
PAYLOAD = 16

# The series' colors: the first four slots of the validated categorical palette, in fixed order. The markers are the
# second encoding the palette's contrast check asks for.
SERIES_STYLE = {
    "udp": ("#2a78d6", "o", "UDP"),
    "afxdp": ("#eb6834", "s", "AF_XDP"),
    "rdma": ("#1baf7a", "^", "RDMA (RoCE)"),
    "rdma_ib": ("#eda100", "D", "RDMA (InfiniBand)"),
}


@dataclass(frozen=True)
class Point:
    """One run of the grid: one load point of one curve."""

    series: str  # udp | afxdp | rdma | rdma_ib
    servers: int
    workload: str
    reads: str
    clients: int
    outstanding: int
    nodes: int = NODES  # the hosts of the experiment: the members, then the client nodes

    @property
    def backend(self) -> str:
        """The backend word of the program: rdma for both RDMA series."""
        return "rdma" if self.series.startswith("rdma") else self.series

    @property
    def ipoib(self) -> bool:
        """Whether the point runs on the IPoIB plane (the r320's InfiniBand port)."""
        return self.series == "rdma_ib"

    @property
    def slug(self) -> str:
        """The point's file stem."""
        return f"{self.series}_n{self.servers}_{self.workload}_{self.reads}_c{self.clients}_o{self.outstanding}"

    def variables(self, results_file: str = "", results_dir: str = "") -> dict[str, str]:
        """The play's variables for this point."""
        return {
            "backend": self.backend,
            "get_pct": str(WORKLOADS[self.workload]),
            "servers": str(self.servers),
            "clients": str(self.clients),
            "outstanding": str(self.outstanding),
            "reads": self.reads,
            "registers": str(REGISTERS),
            "dist": "uniform",
            "ops": str(OPS),
            "warmup": str(WARMUP),
            "payload": str(PAYLOAD),
            "client_procs": "1",
            "use_ipoib": "true" if self.ipoib else "false",
            "node_count": str(self.nodes),
            "results_file": results_file,
            "results_dir": results_dir,
        }


def ladder(spare: int, depth: int = CLIENT_DEPTH) -> list[tuple[int, int]]:
    """The load points of one curve, as (client nodes, operations in flight each), in order of offered load.

    One client node up to `depth` operations in flight, then 2 ... `spare` client nodes at `depth`, then the `spare`
    nodes at the larger window sizes. Clients are added at the depth, near the one-client knee, rather than at 64,
    where every lane's latency is already inflated by the queue.
    """
    points = [(1, outstanding) for outstanding in OUTSTANDING if outstanding <= depth]
    points += [(clients, depth) for clients in range(2, spare + 1)]
    points += [(spare, outstanding) for outstanding in OUTSTANDING if outstanding > depth]
    return points


def grid(
    series: Iterable[str],
    servers: Iterable[int],
    workloads: Iterable[str],
    reads: Iterable[str],
    depth: int = CLIENT_DEPTH,
    nodes: int = NODES,
) -> list[Point]:
    """Every point of the campaign, curve by curve."""
    return [
        Point(one_series, count, workload, read_mode, clients, outstanding, nodes)
        for one_series in series
        for count in servers
        for workload in workloads
        for read_mode in reads
        if workload != "write" or read_mode == "ranked"  # a write-only run has no read to choose
        for clients, outstanding in ladder(nodes - count, depth)
    ]


def coarse(point: Point, depth: int = CLIENT_DEPTH) -> bool:
    """Whether the point is one of the coarse pass: five points per curve, its shape at about half the runs."""
    if point.clients == 1:
        return point.outstanding in {1, 4, depth}
    return point.clients == point.nodes - point.servers and point.outstanding in {depth, OUTSTANDING[-1]}


def selected(args: argparse.Namespace) -> list[Point]:
    """The points the command line selects, the coarse pass first."""
    if any(count >= args.nodes for count in args.servers):
        raise SystemExit(f"--servers {args.servers} must leave a client node among the --nodes {args.nodes}")
    series = list(args.backends) + (["rdma_ib"] if args.ipoib else [])
    points = grid(series, args.servers, args.workloads, args.reads, args.depth, args.nodes)
    first = [point for point in points if coarse(point, args.depth)]
    if getattr(args, "coarse", False):
        return first
    return first + [point for point in points if not coarse(point, args.depth)]


def command_points(args: argparse.Namespace) -> int:
    """Print the grid, one run per line."""
    for point in selected(args):
        print(point.slug, json.dumps(point.variables(), sort_keys=True))
    return 0


def command_run(args: argparse.Namespace) -> int:
    """Run the grid on a preset, resuming past the points already written."""
    out = Path(args.out or ROOT / "results" / "adp" / args.preset).resolve()
    out.mkdir(parents=True, exist_ok=True)
    pin = args.pin_core or ""
    for existing in sorted(out.glob("*.json")):
        result = json.loads(existing.read_text())
        if not isinstance(result, dict) or "run" not in result:
            continue  # not a result file
        recorded = result["run"].get("variables", {}).get("pin_core", "")
        if recorded != pin:
            raise SystemExit(f"{existing} was run with pin_core {recorded!r}, not {pin!r}: use another --out")
    failures = []
    for point in selected(args):
        result = out / f"{point.slug}.json"
        if result.exists():
            continue
        # One JSON argument: ansible splits `-e key=value` on spaces, and a checkout's path may hold some.
        variables = point.variables(str(result), str(out / point.slug))
        if pin:
            variables["pin_core"] = pin
        command = ["just", "_play", args.preset, "adp_ycsb.yaml", "-e " + shlex.quote(json.dumps(variables))]
        if args.dry_run:
            print(shlex.join(command))
            continue
        print(f"== {point.slug}", flush=True)
        done = subprocess.run(command, cwd=ROOT, check=False)
        if done.returncode != 0:
            failures.append(point.slug)
            print(f"!! {point.slug} failed (rc {done.returncode})", file=sys.stderr, flush=True)
    if failures:
        print(f"{len(failures)} points failed: {' '.join(failures)}", file=sys.stderr)
        return 1
    return 0


# --- the table ---------------------------------------------------------------------------------------------------


@dataclass
class Row:
    """One point of the table."""

    preset: str
    series: str
    servers: int
    workload: str
    reads: str
    clients: int
    outstanding: int
    offered: int
    throughput_ops: float
    p50_us: float
    p99_us: float
    get_p50_us: float
    get_p99_us: float
    upd_p50_us: float
    upd_p99_us: float
    aborts_per_op: float
    refreshes_per_op: float
    rounds_per_op: float
    source: str  # dumps | lines: where the percentiles come from
    loaded: str  # yes | no | unknown: whether every client was loading before any window opened
    max_us: float  # the slowest measured operation of any client


def percentile(sorted_values: list[float], share: float) -> float:
    """The `share`-quantile by rank, as the programs compute it (no interpolation)."""
    if not sorted_values:
        return math.nan
    return sorted_values[int(share * (len(sorted_values) - 1))]


def read_dumps(directory: Path) -> dict[str, list[float]]:
    """Every operation of every client dump under `directory`, by kind ('g' and 'u'), and all of them ('all')."""
    samples: dict[str, list[float]] = {"all": [], "g": [], "u": []}
    for dump in sorted(directory.glob("*.csv")):
        with dump.open(newline="") as handle:
            for row in csv.DictReader(handle):
                value = float(row["us"])
                samples["all"].append(value)
                samples.setdefault(row["kind"], []).append(value)
    for values in samples.values():
        values.sort()
    return samples


def all_loaded(lines: list[dict[str, str]]) -> str:
    """Whether every client started its load before any client opened its window: `yes`, `no`, or `unknown` for
    records without the wall-clock fields. The clients keep their load after their windows, so this is the condition
    for every window to run under the whole load of the point."""
    try:
        starts = [int(line["load_start_ms"]) for line in lines]
        windows = [int(line["window_start_ms"]) for line in lines]
    except KeyError:
        return "unknown"
    return "yes" if max(starts) <= min(windows) else "no"


def record_maxima(lines: list[dict[str, str]]) -> list[float]:
    """The slowest operation of each client record that has the field (an older binary printed none)."""
    return [float(line["max_us"]) for line in lines if "max_us" in line]


def row_of(result_path: Path) -> Row | None:
    """The table row of one result file, or None when it holds no ADP-RESULT line."""
    result = json.loads(result_path.read_text())
    variables = result["run"]["variables"]
    lines = [record["fields"] for record in result["records"] if record["prefix"] == "ADP-RESULT"]
    if not lines:
        return None

    throughput = sum(float(line["thr_ops_s"]) for line in lines)
    aborts = sum(float(line["aborts_per_op"]) for line in lines) / len(lines)
    refreshes = sum(float(line.get("refreshes_per_op", "0")) for line in lines) / len(lines)
    rounds = sum(float(line["rounds_per_op"]) for line in lines) / len(lines)
    directory = result_path.with_suffix("")
    dumps = len(list(directory.glob("*.csv")))
    samples = read_dumps(directory) if dumps == len(lines) else {"all": []}
    if samples["all"]:
        source = "dumps"
        quantiles = [percentile(samples[kind], share) for kind in ("all", "g", "u") for share in (0.50, 0.99)]
    else:
        # No dump, or not one per client: the worst client's percentiles, an upper bound of the merged ones.
        if dumps:
            print(
                f"{result_path.name}: {dumps} dumps for {len(lines)} clients, the records' percentiles", file=sys.stderr
            )
        source = "lines"
        quantiles = [
            max(float(line[f"{prefix}{name}"]) for line in lines)
            for prefix in ("", "get_", "upd_")
            for name in ("p50_us", "p99_us")
        ]

    series = "rdma_ib" if variables.get("use_ipoib") == "true" else variables["backend"]
    workload = {str(value): name for name, value in WORKLOADS.items()}.get(variables["get_pct"], variables["get_pct"])
    clients = int(variables["clients"])
    outstanding = int(variables["outstanding"])
    return Row(
        preset=result["run"]["tier"],
        series=series,
        servers=int(variables["servers"]),
        workload=workload,
        reads=variables["reads"],
        clients=clients,
        outstanding=outstanding,
        offered=clients * outstanding,
        throughput_ops=throughput,
        p50_us=quantiles[0],
        p99_us=quantiles[1],
        get_p50_us=quantiles[2],
        get_p99_us=quantiles[3],
        upd_p50_us=quantiles[4],
        upd_p99_us=quantiles[5],
        aborts_per_op=aborts,
        refreshes_per_op=refreshes,
        rounds_per_op=rounds,
        source=source,
        loaded=all_loaded(lines),
        max_us=samples["all"][-1] if samples["all"] else max(record_maxima(lines), default=math.nan),
    )


def command_table(args: argparse.Namespace) -> int:
    """Write the CSV of every result file under the given directories."""
    rows = []
    for directory in args.out:
        for path in sorted(Path(directory).glob("*.json")):
            row = row_of(path)
            if row is not None:
                rows.append(row)
    if not rows:
        print("no ADP-RESULT result file found", file=sys.stderr)
        return 1
    rows.sort(key=lambda row: (row.preset, row.series, row.servers, row.workload, row.reads, row.offered))
    lines_only = [row for row in rows if row.source == "lines"]
    if lines_only:
        print(
            f"!! {len(lines_only)} points have no latency dump: their percentiles are the worst client's, an upper bound",
            file=sys.stderr,
        )
    for row in rows:
        if row.loaded == "no":
            print(
                f"!! {row.preset} {row.series} n={row.servers} {row.workload} {row.reads} {row.clients}x{row.outstanding}:"
                " a client's window opened before every client was loading",
                file=sys.stderr,
            )
    if args.csv == "-":
        write_rows(sys.stdout, rows)
    else:
        with Path(args.csv).open("w", newline="") as target:
            write_rows(target, rows)
    return 0


def write_rows(target: TextIO, rows: list[Row]) -> None:
    """The CSV of `rows` on `target`, floats with two decimals."""
    writer = csv.DictWriter(target, fieldnames=list(asdict(rows[0]).keys()), lineterminator="\n")
    writer.writeheader()
    for row in rows:
        writer.writerow(
            {key: (f"{value:.2f}" if isinstance(value, float) else value) for key, value in asdict(row).items()}
        )


# --- the figures -------------------------------------------------------------------------------------------------


def load_table(path: Path) -> list[dict[str, str]]:
    """The CSV `table` wrote."""
    with path.open(newline="") as handle:
        return list(csv.DictReader(handle))


def curve(rows: list[dict[str, str]]) -> tuple[list[float], list[float], list[float]]:
    """One curve's points in load order: throughput (kops/s), median and 99th percentile (µs)."""
    ordered = sorted(rows, key=lambda row: (int(row["offered"]), int(row["clients"])))
    return (
        [float(row["throughput_ops"]) / 1000 for row in ordered],
        [float(row["p50_us"]) for row in ordered],
        [float(row["p99_us"]) for row in ordered],
    )


def plot_grid(pyplot, rows: list[dict[str, str]], preset: str, reads: str, target: Path) -> None:
    """The latency-throughput grid of one preset: workloads by replica counts, one curve per backend."""
    workloads = [name for name in WORKLOADS if any(row["workload"] == name for row in rows)]
    servers = sorted({int(row["servers"]) for row in rows})
    figure, axes = pyplot.subplots(
        len(workloads), len(servers), figsize=(2.15 * len(servers), 1.9 * len(workloads)), squeeze=False, sharey=True
    )
    for row_index, workload in enumerate(workloads):
        for column_index, count in enumerate(servers):
            axis = axes[row_index][column_index]
            for series, (color, marker, label) in SERIES_STYLE.items():
                mine = [
                    row
                    for row in rows
                    if row["series"] == series
                    and row["workload"] == workload
                    and int(row["servers"]) == count
                    and (row["reads"] == reads or workload == "write")
                ]
                if not mine:
                    continue
                throughput, median, tail = curve(mine)
                axis.plot(
                    throughput, median, color=color, marker=marker, markersize=4, linewidth=1.5, label=f"{label} p50"
                )
                axis.plot(
                    throughput,
                    tail,
                    color=color,
                    marker=marker,
                    markersize=4,
                    linewidth=1.0,
                    linestyle="--",
                    markerfacecolor="none",
                    label=f"{label} p99",
                )
            axis.set_yscale("log")
            axis.grid(True, which="major", color="#e4e3df", linewidth=0.6)
            axis.set_title(f"{workload}, n = {count}", fontsize=9)
            if row_index == len(workloads) - 1:
                axis.set_xlabel("throughput (kops/s)", fontsize=8)
            if column_index == 0:
                axis.set_ylabel("latency (µs)", fontsize=8)
            axis.tick_params(labelsize=7)
            for spine in ("top", "right"):
                axis.spines[spine].set_visible(False)
    handles, labels = axes[0][0].get_legend_handles_labels()
    for axis_row in axes:
        for axis in axis_row:
            for handle, label in zip(*axis.get_legend_handles_labels(), strict=True):
                if label not in labels:
                    handles.append(handle)
                    labels.append(label)
    figure.legend(handles, labels, loc="lower center", ncol=4, fontsize=7, frameon=False)
    figure.suptitle(f"Active Disk Paxos on {preset}: latency against throughput ({reads} reads)", fontsize=10)
    figure.tight_layout(rect=(0, 0.07, 1, 0.97))
    figure.savefig(target)
    pyplot.close(figure)


def plot_unloaded(pyplot, rows: list[dict[str, str]], preset: str, target: Path) -> None:
    """The unloaded latency (one client, one operation in flight) against the replica count, per workload."""
    unloaded = [row for row in rows if row["offered"] == "1" and row["reads"] == "ranked"]
    workloads = [name for name in WORKLOADS if any(row["workload"] == name for row in unloaded)]
    if not workloads:
        return
    figure, axes = pyplot.subplots(1, len(workloads), figsize=(2.15 * len(workloads), 2.2), squeeze=False, sharey=True)
    for index, workload in enumerate(workloads):
        axis = axes[0][index]
        for series, (color, marker, label) in SERIES_STYLE.items():
            mine = sorted(
                (row for row in unloaded if row["series"] == series and row["workload"] == workload),
                key=lambda row: int(row["servers"]),
            )
            if mine:
                axis.plot(
                    [int(row["servers"]) for row in mine],
                    [float(row["p50_us"]) for row in mine],
                    color=color,
                    marker=marker,
                    markersize=5,
                    linewidth=1.5,
                    label=label,
                )
        axis.set_title(workload, fontsize=9)
        axis.set_xlabel("member nodes (replicas)", fontsize=8)
        axis.set_xticks(SERVERS)
        axis.grid(True, color="#e4e3df", linewidth=0.6)
        axis.tick_params(labelsize=7)
        for spine in ("top", "right"):
            axis.spines[spine].set_visible(False)
    axes[0][0].set_ylabel("median latency at N = 1 (µs)", fontsize=8)
    # Below the panels, as in the grid: inside one, the legend covers its curves.
    handles, labels = axes[0][0].get_legend_handles_labels()
    figure.legend(handles, labels, loc="lower center", ncol=len(labels), fontsize=7, frameon=False)
    figure.suptitle(f"Active Disk Paxos on {preset}: unloaded latency", fontsize=10)
    figure.tight_layout(rect=(0, 0.1, 1, 0.93))
    figure.savefig(target)
    pyplot.close(figure)


def command_plot(args: argparse.Namespace) -> int:
    """Draw every figure the table has the data for."""
    try:
        import matplotlib

        matplotlib.use("Agg")
        from matplotlib import pyplot
    except ImportError:
        print(
            "plot needs matplotlib: uv run --with matplotlib python3 analysis/adp/campaign.py plot ...", file=sys.stderr
        )
        return 1
    rows = load_table(Path(args.csv))
    target = Path(args.dir)
    target.mkdir(parents=True, exist_ok=True)
    for preset in sorted({row["preset"] for row in rows}):
        mine = [row for row in rows if row["preset"] == preset]
        for reads in sorted({row["reads"] for row in mine}):
            plot_grid(pyplot, mine, preset, reads, target / f"adp-{preset}-{reads}.pdf")
        plot_unloaded(pyplot, mine, preset, target / f"adp-{preset}-unloaded.pdf")
        print(f"wrote the figures of {preset} under {target}")
    return 0


def parser() -> argparse.ArgumentParser:
    """The command line."""
    top = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    commands = top.add_subparsers(dest="command", required=True)

    def grid_options(sub: argparse.ArgumentParser) -> None:
        sub.add_argument("--backends", nargs="+", default=BACKENDS, choices=BACKENDS)
        sub.add_argument("--ipoib", action="store_true", help="add rdma over the IPoIB plane (r320; `just rdma` first)")
        sub.add_argument("--servers", nargs="+", type=int, default=SERVERS, choices=SERVERS)
        sub.add_argument("--workloads", nargs="+", default=list(WORKLOADS), choices=list(WORKLOADS))
        sub.add_argument("--reads", nargs="+", default=["ranked"], choices=["ranked", "fast"])
        sub.add_argument(
            "--depth",
            type=int,
            default=CLIENT_DEPTH,
            choices=OUTSTANDING,
            help="operations in flight per client node on the multi-client rungs",
        )
        sub.add_argument(
            "--nodes",
            type=int,
            default=NODES,
            help="the hosts of the experiment (7 on CloudLab); fewer for a smaller test cluster",
        )

    points = commands.add_parser("points", help="print the grid")
    grid_options(points)
    points.set_defaults(handler=command_points)

    run = commands.add_parser("run", help="run the grid on a preset")
    run.add_argument("preset")
    run.add_argument("--out", help="the directory of the result files (results/adp/<preset>)")
    run.add_argument("--dry-run", action="store_true")
    run.add_argument("--coarse", action="store_true", help="only the coarse pass (see the module's docstring)")
    run.add_argument("--pin-core", help="pin every process to this core (the play's pin_core; core 1 on a tuned tier)")
    grid_options(run)
    run.set_defaults(handler=command_run)

    table = commands.add_parser("table", help="the CSV of the result files")
    table.add_argument("out", nargs="+", help="directories of result files")
    table.add_argument("--csv", default="-", help="the output file (- for stdout)")
    table.set_defaults(handler=command_table)

    plot = commands.add_parser("plot", help="the figures, from the CSV")
    plot.add_argument("csv")
    plot.add_argument("dir")
    plot.set_defaults(handler=command_plot)
    return top


def main_with(argv: list[str]) -> int:
    """Run the subcommand of `argv` (the words after the program's name)."""
    args = parser().parse_args(argv)
    return args.handler(args)


def main() -> int:
    """Run the subcommand of the command line. A closed pipe (`... | head`) ends the program quietly."""
    signal.signal(signal.SIGPIPE, signal.SIG_DFL)
    return main_with(sys.argv[1:])


if __name__ == "__main__":
    sys.exit(main())
