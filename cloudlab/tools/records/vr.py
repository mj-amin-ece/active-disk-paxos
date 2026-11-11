"""The records of the VR benchmark (`vr`): one shape for every configuration of the program."""

from __future__ import annotations

import re
from dataclasses import dataclass

from tools.records.common import parse_line

_TIMEOUT = re.compile(r"^VR-CLIENT-TIMEOUT: completed (\d+)/(\d+)$")


@dataclass(frozen=True)
class Result:
    backend: str
    requests: int
    load: int
    client_node: int
    clients: int
    retransmit_ms: int
    throughput_ops: float
    p50_us: float
    p99_us: float
    p999_us: float
    max_us: float
    mean_us: float


@dataclass(frozen=True)
class ClientTimeout:
    completed: int
    requests: int


def parse_result(line: str) -> Result | None:
    r = parse_line(line)
    if r is None or r.prefix != "VR-RESULT":
        return None
    return Result(
        r.get("backend"),
        int(r.get("requests")),
        int(r.get("load")),
        int(r.get("client_node")),
        int(r.get("clients")),
        int(r.get("retransmit_ms")),
        float(r.get("throughput_ops")),
        float(r.get("p50_us")),
        float(r.get("p99_us")),
        float(r.get("p999_us")),
        float(r.get("max_us")),
        float(r.get("mean_us")),
    )


def parse_client_timeout(line: str) -> ClientTimeout | None:
    """stderr, before `_Exit(2)`: not a record (the colon), parsed on its own."""
    m = _TIMEOUT.match(line.strip())
    return ClientTimeout(int(m.group(1)), int(m.group(2))) if m else None
