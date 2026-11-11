"""The register benchmarks' `DSM-RESULT` (abd, abd_message, abd_onesided, abd_classic, abd_ycsb).

Three shapes share the prefix:

- `abd`/`abd_message`/`abd_onesided` print the ten common fields;
- `abd_classic` adds the workload, servers, registers, payload, warmup, gets, updates and the per-kind percentiles;
- `abd_ycsb` adds the member role, the port and the distribution too.

Fields a shape does not print are None.
"""

from __future__ import annotations

from dataclasses import dataclass

from tools.records.common import opt_float, opt_int, opt_str, parse_line


@dataclass(frozen=True)
class Result:
    role: str
    node: str
    backend: str
    mode: str
    ops: int
    fast_reads: int
    thr_ops_s: float
    p50_us: float
    p99_us: float
    p999_us: float
    fabric: str | None = None  # the RDMA port's link layer the program ran on (`roce`, `infiniband`)
    member_role: str | None = None
    port: int | None = None
    workload: str | None = None
    servers: int | None = None
    registers: int | None = None
    dist: str | None = None
    payload: int | None = None
    warmup: int | None = None
    gets: int | None = None
    updates: int | None = None
    get_p50_us: float | None = None
    get_p99_us: float | None = None
    get_p999_us: float | None = None
    upd_p50_us: float | None = None
    upd_p99_us: float | None = None
    upd_p999_us: float | None = None


@dataclass(frozen=True)
class Ready:
    """`DSM-READY`: a node discovered and with the register created, before it serves or loads."""

    node: str
    role: str  # w | r | p (a pure replica)
    backend: str  # the command line's token (udp | afxdp | rdma | auto)
    mode: str  # the command line's token (auto | message | onesided)


def parse_ready(line: str) -> Ready | None:
    r = parse_line(line)
    if r is None or r.prefix != "DSM-READY":
        return None
    return Ready(r.get("node"), r.get("role"), r.get("backend"), r.get("mode"))


@dataclass(frozen=True)
class Peers:
    """`DSM-PEERS`: the replicas an active node ended up marking unreachable."""

    replicas: int
    unreachable: int


def parse_peers(line: str) -> Peers | None:
    r = parse_line(line)
    if r is None or r.prefix != "DSM-PEERS":
        return None
    return Peers(int(r.get("replicas")), int(r.get("unreachable")))


def parse_result(line: str) -> Result | None:
    r = parse_line(line)
    if r is None or r.prefix != "DSM-RESULT":
        return None
    return Result(
        r.get("role"),
        r.get("node"),
        r.get("backend"),
        r.get("mode"),
        int(r.get("ops")),
        int(r.get("fast_reads")),
        float(r.get("thr_ops_s")),
        float(r.get("p50_us")),
        float(r.get("p99_us")),
        float(r.get("p999_us")),
        fabric=opt_str(r, "fabric"),
        member_role=opt_str(r, "member_role"),
        port=opt_int(r, "port"),
        workload=opt_str(r, "workload"),
        servers=opt_int(r, "servers"),
        registers=opt_int(r, "registers"),
        dist=opt_str(r, "dist"),
        payload=opt_int(r, "payload"),
        warmup=opt_int(r, "warmup"),
        gets=opt_int(r, "gets"),
        updates=opt_int(r, "updates"),
        get_p50_us=opt_float(r, "get_p50_us"),
        get_p99_us=opt_float(r, "get_p99_us"),
        get_p999_us=opt_float(r, "get_p999_us"),
        upd_p50_us=opt_float(r, "upd_p50_us"),
        upd_p99_us=opt_float(r, "upd_p99_us"),
        upd_p999_us=opt_float(r, "upd_p999_us"),
    )
