"""The atomics smoke's lines: two free-form `ATOMIC-SMOKE` sentences and three key=value shapes (`ATOMIC-SMOKE`, `ATOMIC-BATCH`, `ATOMIC-INFLIGHT`)."""

from __future__ import annotations

import re
from dataclasses import dataclass

from tools.records.common import parse_line

_UNSUPPORTED = re.compile(r"^ATOMIC-SMOKE unsupported \(backend=(\S+), one-sided atomics unavailable on this device\)$")
_IDLE = re.compile(r"^ATOMIC-SMOKE target idling \(atomic_words=(\d+)\)$")
_REMOTE_WORD = re.compile(r"^remote_word(\d+)$")


@dataclass(frozen=True)
class Smoke:
    kind: str  # unsupported | idle | result
    backend: str | None = None
    atomic_words: int | None = None
    before: int | None = None
    after: int | None = None
    final: int | None = None
    ok: bool | None = None


@dataclass(frozen=True)
class Batch:
    self_before: int
    self_after: int
    remote_word0: int
    remote_word_index: int  # the N of the second remote_word<N>= field: a word of the passive region nobody writes
    remote_word_value: int
    written: int
    neighbour: int
    self_written: int
    ok: bool


@dataclass(frozen=True)
class Inflight:
    """The third phase of the smoke: four one-sided reads posted to one target at once."""

    target: str
    posted: int
    completed: int
    ok: bool


def parse(line: str) -> Smoke | Batch | Inflight | None:
    line = line.strip()
    if m := _UNSUPPORTED.match(line):
        return Smoke(kind="unsupported", backend=m.group(1))
    if m := _IDLE.match(line):
        return Smoke(kind="idle", atomic_words=int(m.group(1)))
    r = parse_line(line)
    if r is None:
        return None
    if r.prefix == "ATOMIC-SMOKE":
        return Smoke(
            kind="result",
            before=int(r.get("before")),
            after=int(r.get("after")),
            final=int(r.get("final")),
            ok=r.get("ok") == "1",
        )
    if r.prefix == "ATOMIC-INFLIGHT":
        return Inflight(r.get("target"), int(r.get("posted")), int(r.get("completed")), r.get("ok") == "1")
    if r.prefix == "ATOMIC-BATCH":
        idx, val = next(
            (int(m.group(1)), int(v)) for k, v in r.fields if (m := _REMOTE_WORD.match(k)) and k != "remote_word0"
        )
        return Batch(
            int(r.get("self_before")),
            int(r.get("self_after")),
            int(r.get("remote_word0")),
            idx,
            val,
            int(r.get("written")),
            int(r.get("neighbour")),
            int(r.get("self_written")),
            r.get("ok") == "1",
        )
    return None
