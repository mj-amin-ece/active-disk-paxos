"""Record lines: `PREFIX key=value key=value ...` on stdout, one per event.

A record's *shape* is its prefix and the ordered list of its keys. The fold
acceptance compares shapes. The parsers of the analysis scripts live here.
"""

from __future__ import annotations

import re
from collections.abc import Iterable, Iterator
from dataclasses import dataclass

_LINE = re.compile(r"^(?P<prefix>[A-Z]+(?:-[A-Z]+)+) (?P<rest>\S.*)?$")
_FIELD = re.compile(r"^(?P<key>[A-Za-z_][A-Za-z0-9_]*)=(?P<value>\S*)$")


@dataclass(frozen=True)
class Record:
    prefix: str
    fields: tuple[tuple[str, str], ...]

    @property
    def keys(self) -> tuple[str, ...]:
        return tuple(k for k, _ in self.fields)

    def shape(self) -> str:
        """The prefix and the keys in print order, each followed by `=`."""
        return " ".join([self.prefix, *(f"{k}=" for k in self.keys)])

    def get(self, key: str) -> str:
        for k, v in self.fields:
            if k == key:
                return v
        raise KeyError(key)

    def has(self, key: str) -> bool:
        return any(k == key for k, _ in self.fields)

    def as_dict(self) -> dict[str, str]:
        return dict(self.fields)


def parse_line(line: str) -> Record | None:
    """The record a line is, or None: every word after the prefix must be `key=value`."""
    m = _LINE.match(line.rstrip("\n"))
    if m is None:
        return None
    fields: list[tuple[str, str]] = []
    for word in (m.group("rest") or "").split():
        f = _FIELD.match(word)
        if f is None:
            return None
        fields.append((f.group("key"), f.group("value")))
    return Record(m.group("prefix"), tuple(fields))


def records(lines: Iterable[str], prefix: str | None = None) -> Iterator[Record]:
    """Every record among the lines, optionally of one family."""
    for line in lines:
        r = parse_line(line)
        if r is not None and (prefix is None or r.prefix == prefix):
            yield r


def shapes(lines: Iterable[str]) -> set[str]:
    return {r.shape() for r in records(lines)}


def opt_int(r: Record, key: str) -> int | None:
    return int(r.get(key)) if r.has(key) else None


def opt_float(r: Record, key: str) -> float | None:
    return float(r.get(key)) if r.has(key) else None


def opt_str(r: Record, key: str) -> str | None:
    return r.get(key) if r.has(key) else None
