"""`register_load`'s `LOAD-RESULT`: the raw register primitives under load."""

from __future__ import annotations

from dataclasses import dataclass

from tools.records.common import parse_line


@dataclass(frozen=True)
class Result:
    role: str
    node: str
    backend: str
    mode: str
    op: str
    target: str
    ops: int
    swapped: int
    thr_ops_s: float
    p50_us: float
    p99_us: float
    p999_us: float


def parse_result(line: str) -> Result | None:
    r = parse_line(line)
    if r is None or r.prefix != "LOAD-RESULT":
        return None
    return Result(
        r.get("role"),
        r.get("node"),
        r.get("backend"),
        r.get("mode"),
        r.get("op"),
        r.get("target"),
        int(r.get("ops")),
        int(r.get("swapped")),
        float(r.get("thr_ops_s")),
        float(r.get("p50_us")),
        float(r.get("p99_us")),
        float(r.get("p999_us")),
    )
