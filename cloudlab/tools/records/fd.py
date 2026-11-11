"""The failure-detector records (`fd`, with its `ukharon` and `fide` variants).

Operational runs print `FD-CONFIG` (with `hb_ms`/`check_ms` and `t_real_ns`),
`FD-DEATH-PLANNED`, `FD-SUSPECT`, `FD-FAILURE-RECV` and, for the threaded
variants, `FD-PROBE`. False-positive probes print `FD-CONFIG` (with
`hb_us`/`check_us` or `timeout_us`, no `t_real_ns`), `FD-FP-COUNT`,
`FD-GAP-HIST` and `FD-FP-SUMMARY`. Which optional fields a variant prints is
in records.md; the dataclasses carry them as None when absent.
"""

from __future__ import annotations

from dataclasses import dataclass

from tools.records.common import Record, opt_int, parse_line


@dataclass(frozen=True)
class Config:
    node: str
    index: int
    n: int
    variant: str
    hb_us: int  # hb_ms * 1000 for the operational programs, hb_us for the probes
    x_name: str  # "check" or "timeout": the second interval's name as printed
    x_us: int
    isolation: str
    backend: str
    t_steady_ns: int
    t_real_ns: int | None  # operational programs only
    links: int | None  # the all-to-all probes that print it


@dataclass(frozen=True)
class DeathPlanned:
    t_real_ns: int
    t_steady_ns: int


@dataclass(frozen=True)
class Suspect:
    pred: int
    name: str
    t_real_ns: int
    t_steady_ns: int
    last_hb_steady_ns: int
    last_hb_real_ns: int | None  # the threaded variants (ukharon, ukharon_timeout)
    pred_hb: int | None  # absent in fide
    read_error: bool  # ukharon_pull's trailing read_error=1


@dataclass(frozen=True)
class FailureRecv:
    idx: int
    name: str
    from_: str
    t_real_ns: int
    t_steady_ns: int


@dataclass(frozen=True)
class Probe:
    peer: str  # the probed node's name, as the program prints from.name()
    offset_ns: int
    rtt_ns: int


@dataclass(frozen=True)
class FpCount:
    fp: int
    elapsed_s: float


@dataclass(frozen=True)
class FpSummary:
    variant: str
    hb_us: int
    x_name: str
    x_us: int
    links: int | None
    fp: int
    elapsed_s: float
    fp_per_min: float


@dataclass(frozen=True)
class GapHist:
    variant: str
    links: int
    obs_s: float
    min_us: int
    bpd: int
    under: int
    over: int
    data: dict[int, int]


FdRecord = Config | DeathPlanned | Suspect | FailureRecv | Probe | FpCount | FpSummary | GapHist


def _interval(r: Record) -> tuple[int, str, int]:
    """(hb_us, x_name, x_us): ms fields are scaled to microseconds."""
    if r.has("hb_ms"):
        return round(float(r.get("hb_ms")) * 1000), "check", round(float(r.get("check_ms")) * 1000)
    hb = int(r.get("hb_us"))
    if r.has("timeout_us"):
        return hb, "timeout", int(r.get("timeout_us"))
    return hb, "check", int(r.get("check_us"))


def parse(line: str) -> FdRecord | None:
    r = parse_line(line)
    if r is None or not r.prefix.startswith("FD-"):
        return None
    match r.prefix:
        case "FD-CONFIG":
            hb, x_name, x = _interval(r)
            return Config(
                r.get("node"),
                int(r.get("index")),
                int(r.get("n")),
                r.get("variant"),
                hb,
                x_name,
                x,
                r.get("isolation"),
                r.get("backend"),
                int(r.get("t_steady_ns")),
                opt_int(r, "t_real_ns"),
                opt_int(r, "links"),
            )
        case "FD-DEATH-PLANNED":
            return DeathPlanned(int(r.get("t_real_ns")), int(r.get("t_steady_ns")))
        case "FD-SUSPECT":
            return Suspect(
                int(r.get("pred")),
                r.get("name"),
                int(r.get("t_real_ns")),
                int(r.get("t_steady_ns")),
                int(r.get("last_hb_steady_ns")),
                opt_int(r, "last_hb_real_ns"),
                opt_int(r, "pred_hb"),
                r.has("read_error") and r.get("read_error") == "1",
            )
        case "FD-FAILURE-RECV":
            return FailureRecv(
                int(r.get("idx")), r.get("name"), r.get("from"), int(r.get("t_real_ns")), int(r.get("t_steady_ns"))
            )
        case "FD-PROBE":
            return Probe(r.get("peer"), int(r.get("offset_ns")), int(r.get("rtt_ns")))
        case "FD-FP-COUNT":
            return FpCount(int(r.get("fp")), float(r.get("elapsed_s")))
        case "FD-FP-SUMMARY":
            hb, x_name, x = _interval(r)
            return FpSummary(
                r.get("variant"),
                hb,
                x_name,
                x,
                opt_int(r, "links"),
                int(r.get("fp")),
                float(r.get("elapsed_s")),
                float(r.get("fp_per_min")),
            )
        case "FD-GAP-HIST":
            data = {int(k): int(v) for k, v in (pair.split(":") for pair in r.get("data").split(",") if pair)}
            return GapHist(
                r.get("variant"),
                int(r.get("links")),
                float(r.get("obs_s")),
                int(r.get("min_us")),
                int(r.get("bpd")),
                int(r.get("under")),
                int(r.get("over")),
                data,
            )
        case _:
            return None
