#!/usr/bin/env python3
"""The medians of an A/B file written by `ab.sh`.

Per cell and metric: the median on the old tree, the median on the new tree, their delta in percent, and each
tree's runs (min..max, n). Then the runs that failed (a non-zero rc), per tree and cell. The table covers the round
trip (lower is better), the throughput (higher), the p50 (lower) and the detectors' detection latency (lower).
A gated delta worse than 5 % is printed in bold; the detection latency is reported, not gated.

Usage: ab_table.py <ab-file> [tier-label] [old-label] [new-label]
"""

from __future__ import annotations

import re
import statistics
import sys
from collections import defaultdict
from pathlib import Path

USAGE = "usage: ab_table.py <ab-file> [tier-label] [old-label] [new-label]"
# One line of the A/B file: `<tree> rep=<n> cell=<name> rc=<rc> [<metric>=<value> ...]`.
LINE = re.compile(r"(old|new) rep=(\d+) cell=(\S+) rc=(-?\d+) ?(.*)")
METRIC = re.compile(r"\b(rt_us|throughput_ops|p50_us|[wr]_thr_ops_s|[wr]_p50_us|detect_ms)=([0-9.]+)")
# The metrics of the register cells are per role: w_ for the writer's line, r_ for the reader's.
# The detectors' detection latency (the kernel twins' cells): lower is better.
LOWER_IS_BETTER = {
    "rt_us": True,
    "p50_us": True,
    "throughput_ops": False,
    "w_thr_ops_s": False,
    "r_thr_ops_s": False,
    "w_p50_us": True,
    "r_p50_us": True,
    "detect_ms": True,
}
# Reported, not gated: detection lands on the ticks of the heartbeat (100 ms). A 5 % bound on ~300 ms would flag
# the spread of the tick itself over five rounds.
REPORTED_ONLY = frozenset({"detect_ms"})
BOUND_PERCENT = 5.0  # the gate: no milestone more than 5 % slower on any backend


def run_ab_table(path: str | Path, label: str | None = None, old_label: str = "old", new_label: str = "new") -> str:
    """The Markdown table of the A/B file at `path`, with the failed runs after it, one line each.

    The cell column is titled by `label` (the path of the file by default) and the two tree columns by their labels."""
    values: dict[tuple[str, str, str], list[float]] = defaultdict(list)  # (cell, metric, tree) -> the runs
    failed: dict[tuple[str, str], int] = defaultdict(int)  # (tree, cell) -> the runs with a non-zero rc
    for line in Path(path).read_text().splitlines():
        m = LINE.match(line.strip())
        if not m:
            continue
        tree, _, cell, rc, rest = m.groups()
        if rc != "0":
            failed[(tree, cell)] += 1
            continue
        for found in METRIC.finditer(rest):
            values[(cell, found.group(1), tree)].append(float(found.group(2)))

    out = [
        f"| cell ({label or path}) | metric | {old_label}: median (min..max) | {new_label}: median (min..max) | delta of the medians |",
        "|---|---|---|---|---|",
    ]
    for cell, metric in sorted({(c, k) for (c, k, _) in values}):
        old, new = values.get((cell, metric, "old"), []), values.get((cell, metric, "new"), [])
        if not old or not new:
            continue
        median_old, median_new = statistics.median(old), statistics.median(new)
        delta = (median_new - median_old) / median_old * 100.0
        worse = metric not in REPORTED_ONLY and (
            delta > BOUND_PERCENT if LOWER_IS_BETTER[metric] else delta < -BOUND_PERCENT
        )
        shown = f"{delta:+.1f} %" + (" (reported, not gated)" if metric in REPORTED_ONLY else "")
        old_runs = f"{median_old:g} ({min(old):g}..{max(old):g}, n={len(old)})"
        new_runs = f"{median_new:g} ({min(new):g}..{max(new):g}, n={len(new)})"
        out.append(f"| {cell} | {metric} | {old_runs} | {new_runs} | {'**' + shown + '**' if worse else shown} |")
    for (tree, cell), n in sorted(failed.items()):
        out.append(f"\nfailed runs: {tree} {cell}: {n}")
    return "\n".join(out)


def main(argv: list[str]) -> int:
    if not 1 <= len(argv) <= 4:
        print(USAGE, file=sys.stderr)
        return 2
    print(run_ab_table(*argv))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
