"""The record lines of the primitives baseline (`examples/primitives.cpp`).

One `PRIM-RESULT` per primitive the initiator timed, and a `PRIM-SKIP` for one it could not time on this backend or
cluster. `PRIM-DONE` when it is through (the run role waits for it).
"""

from __future__ import annotations

from dataclasses import dataclass

from tools.records.common import parse_line


@dataclass(frozen=True)
class Result:
    primitive: str  # send | send_w8 | ack | quorum | ack_kernel | quorum_kernel | read | write | cas
    backend: str
    power: str  # auto | high | balanced | low: the initiator's power level (the loop's wait)
    n: int
    p50_us: float
    p99_us: float


@dataclass(frozen=True)
class Skip:
    primitive: str
    reason: str


@dataclass(frozen=True)
class Done:
    primitives: int


def parse(line: str) -> Result | Skip | Done | None:
    r = parse_line(line.strip())
    if r is None:
        return None
    if r.prefix == "PRIM-RESULT":
        return Result(
            r.get("primitive"),
            r.get("backend"),
            r.get("power"),
            int(r.get("n")),
            float(r.get("p50_us")),
            float(r.get("p99_us")),
        )
    if r.prefix == "PRIM-SKIP":
        return Skip(r.get("primitive"), r.get("reason"))
    if r.prefix == "PRIM-DONE":
        return Done(int(r.get("primitives")))
    return None
