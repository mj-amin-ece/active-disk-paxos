#!/usr/bin/env python3
"""The table of the baseline, from a directory `actions.sh` filled.

One row per primitive the initiator timed (`primitives-<backend>-<power>.json`) and one per register role of the
register cells (`registers-<backend>-<mode>.json`). The `perf stat` counters of a host sit beside each result file
(`<result>.<host>.stat.txt`). They are read into cycles and instructions per operation and the CPU share
(task-clock over the wall time). The window is the whole run (the discovery, the load and the moments before the
reap), and the page says so.

Usage: `actions_table.py <outdir>` prints the markdown table."""

from __future__ import annotations

import json
import re
import sys
from pathlib import Path
from typing import Any

_COUNTER = re.compile(r"^\s*([\d,.]+)\s+(?:msec\s+)?([a-z-]+)")
_ELAPSED = re.compile(r"^\s*([\d.]+)\s+seconds time elapsed")


def counters(stat_text: str) -> dict[str, float]:
    """`perf stat -o`'s counters by name (`task-clock` in milliseconds, `cycles`, `instructions`) and `elapsed` in seconds."""
    out: dict[str, float] = {}
    for line in stat_text.splitlines():
        if m := _ELAPSED.match(line):
            out["elapsed"] = float(m.group(1))
        elif m := _COUNTER.match(line):
            out[m.group(2)] = float(m.group(1).replace(",", ""))
    return out


def _stat_for(result: Path, host: str) -> dict[str, float]:
    stat = result.with_name(f"{result.stem}.{host}.stat.txt")
    return counters(stat.read_text()) if stat.is_file() else {}


def _per_op(stat: dict[str, float], ops: int, key: str) -> float | None:
    return round(stat[key] / ops, 3) if key in stat and ops > 0 else None


def _share(stat: dict[str, float]) -> float | None:
    if "task-clock" in stat and stat.get("elapsed", 0) > 0:
        return round(stat["task-clock"] / 1000.0 / stat["elapsed"], 3)
    return None


def rows(outdir: Path) -> list[dict[str, Any]]:
    """The rows of the table from the result files of the directory, in file order.

    A primitives run gives its primitive rows (the latencies), then one `run` row per host. A `run` row holds the
    counters over the operations of the run in total: the primitives timed times their n. That is the mean of the
    run, not of one primitive. The rows of the responders follow the row of the initiator. The register cells give
    their role rows: the latencies and the whole-life counters of the node, which serves on after its line."""
    out: list[dict[str, Any]] = []
    for result in sorted(outdir.glob("primitives-*.json")):
        data = json.loads(result.read_text())
        results = [r for r in data["records"] if r["prefix"] == "PRIM-RESULT"]
        total_ops = sum(int(r["fields"]["n"]) for r in results)
        if not results:
            continue
        backend, power = results[0]["fields"]["backend"], results[0]["fields"]["power"]
        for record in results:
            f = record["fields"]
            out.append(
                {
                    "backend": f["backend"],
                    "primitive": f["primitive"],
                    "power": f["power"],
                    "n": int(f["n"]),
                    "p50_us": float(f["p50_us"]),
                    "p99_us": float(f["p99_us"]),
                    "cycles_per_op": None,
                    "instructions_per_op": None,
                    "cpu_share": None,
                }
            )
        initiator = results[0]["host"]
        hosts = sorted(
            {path.name[len(result.stem) + 1 : -len(".stat.txt")] for path in outdir.glob(f"{result.stem}.*.stat.txt")}
        )
        for host in [initiator] + [h for h in hosts if h != initiator]:
            stat = _stat_for(result, host)
            if not stat:
                continue
            role = "initiator" if host == initiator else "responder"
            out.append(
                {
                    "backend": backend,
                    "primitive": f"run: {role} ({host})",
                    "power": power,
                    "n": total_ops,
                    "p50_us": None,
                    "p99_us": None,
                    "cycles_per_op": _per_op(stat, total_ops, "cycles"),
                    "instructions_per_op": _per_op(stat, total_ops, "instructions"),
                    "cpu_share": _share(stat),
                }
            )
    for result in sorted(outdir.glob("registers-*.json")):
        data = json.loads(result.read_text())
        mode = data["run"]["variables"].get("dsm_mode", "")
        for record in data["records"]:
            if record["prefix"] != "DSM-RESULT":
                continue
            f = record["fields"]
            stat = _stat_for(result, record["host"])
            ops = int(f["ops"])
            role = "write" if f["role"] == "w" else "read"
            out.append(
                {
                    "backend": f["backend"],
                    "primitive": f"register {role} ({mode})",
                    "power": "auto, the node's life",
                    "n": ops,
                    "p50_us": float(f["p50_us"]),
                    "p99_us": float(f["p99_us"]),
                    "cycles_per_op": _per_op(stat, ops, "cycles"),
                    "instructions_per_op": _per_op(stat, ops, "instructions"),
                    "cpu_share": _share(stat),
                }
            )
    return out


def _fmt(value: float | None, kind: str) -> str:
    if value is None:
        return "—"
    if kind == "sci":
        return f"{value:.2e}"
    if kind == "pct":
        return f"{round(value * 100):d} %"
    return f"{value:g}"


def render(table_rows: list[dict[str, Any]]) -> str:
    """The markdown table."""
    lines = [
        "| backend | primitive | power | p50 (µs) | p99 (µs) | cycles / op | instructions / op | CPU share |",
        "|---|---|---|---|---|---|---|---|",
    ]
    for r in table_rows:
        lines.append(
            f"| {r['backend']} | {r['primitive']} | {r['power']} | {_fmt(r['p50_us'], 'g')} | {_fmt(r['p99_us'], 'g')} | {_fmt(r['cycles_per_op'], 'sci')} | "
            f"{_fmt(r['instructions_per_op'], 'sci')} | {_fmt(r['cpu_share'], 'pct')} |"
        )
    return "\n".join(lines)


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print("usage: actions_table.py <outdir>", file=sys.stderr)
        return 2
    print(render(rows(Path(argv[1]))))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
