#!/usr/bin/env python3
"""The layering check: no include of the library points from a layer to a layer above it.

Every `#include "..."` under include/ and src/ is an edge from the including
file's layer to the included path's layer. A layer includes only its own layer
and the layers below it (rule 1). Layers 8 and 9 include of layer 7 only the
interface headers (rule 2). An edge on ALLOWED is reported, not failed; each
entry carries a note the report prints. The facade header's direct
includes are checked against FACADE_INCLUDES (rule 3). A file the map does not
place is an error: a new top-level directory is a layering decision, not an
accident.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from dataclasses import asdict, dataclass, field
from pathlib import Path

LAYERS: dict[str, int] = {
    "utils": 1,
    "mem": 1,
    "net": 2,
    "system": 3,
    "discovery": 4,
    "meta": 5,
    "xdp": 6,
    "backends": 7,
    "runtime": 8,
    "commpass": 9,
    "commpass.h": 9,
    "commpass.cpp": 9,
}
INTERFACE_HEADERS = (
    "backends/backend.h",
    "backends/registry.h",
    "backends/one_sided.h",
)  # the capability is an interface
FACADE = "include/commpass.h"
FACADE_INCLUDES = (
    "meta/",
    "runtime/actions/",
    "runtime/async/",
    "runtime/registers/register.h",
    "commpass/options.h",
    "xdp/quorum_handle.h",
)
# (source, target, note): empty; an entry is a deliberate decision, never a shortcut.
ALLOWED: tuple[tuple[str, str, str], ...] = ()
INCLUDE = re.compile(r'^\s*#include\s+["<]([^">]+)[">]')


@dataclass(frozen=True)
class Violation:
    source: str
    target: str
    line: int
    rule: int
    note: str = ""


@dataclass
class Report:
    violations: list[Violation] = field(default_factory=list)
    allowed: list[Violation] = field(default_factory=list)
    unmapped: list[str] = field(default_factory=list)
    facade: list[str] = field(default_factory=list)


def layer_of_include(target: str) -> int | None:
    return LAYERS.get(target.split("/", 1)[0])


def layer_of_source(rel: str) -> int | None:
    parts = rel.split("/")
    if parts[0] not in ("include", "src") or len(parts) < 2:
        return None
    return LAYERS.get(parts[1])


def _resolve(source: str, target: str) -> str:
    """A relative include (`"socket.h"` from backends/afxdp/) resolved against the including file's directory.

    A path the map places (`"commpass.h"`, `"net/socket.h"`) is taken as is; only an unplaced one is tried relative.
    """
    if layer_of_include(target) is not None:
        return target
    base = Path(*Path(source).parent.parts[1:])  # strip include/ or src/
    candidate = (base / target).as_posix()
    return candidate if layer_of_include(candidate) is not None else target


def check(root: Path) -> Report:
    report = Report()
    allowed = {(s, t): note for s, t, note in ALLOWED}
    for folder in ("include", "src"):
        if not (root / folder).is_dir():
            continue
        for path in sorted((root / folder).rglob("*")):
            if path.suffix not in (".h", ".cpp"):
                continue
            rel = path.relative_to(root).as_posix()
            src_layer = layer_of_source(rel)
            if src_layer is None:
                report.unmapped.append(rel)
                continue
            for number, line in enumerate(path.read_text().splitlines(), 1):
                m = INCLUDE.match(line)
                if not m:
                    continue
                if line.lstrip().startswith("#include <") and not (root / "include" / m.group(1)).exists():
                    continue  # a system header (<net/if.h> is not the net layer); an angle include of a project header is an edge
                target = _resolve(rel, m.group(1))
                dst_layer = layer_of_include(target)
                if dst_layer is None:
                    report.unmapped.append(f"{rel}:{number} -> {target}")
                    continue
                rule = 0
                if dst_layer > src_layer:
                    rule = 1
                elif src_layer >= 8 and dst_layer == 7 and target not in INTERFACE_HEADERS:
                    rule = 2
                if rule:
                    v = Violation(rel, target, number, rule, allowed.get((rel, target), ""))
                    (report.allowed if (rel, target) in allowed else report.violations).append(v)
                if rel == FACADE and not target.startswith(FACADE_INCLUDES):
                    report.facade.append(target)
    return report


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=(__doc__ or "").splitlines()[0])
    _ = parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[2])
    _ = parser.add_argument("--format", choices=("text", "json"), default="text")
    args = parser.parse_args(argv)
    root: Path = args.root  # pyright: ignore[reportAny]
    output: str = args.format  # pyright: ignore[reportAny]
    report = check(root)
    if output == "json":
        print(
            json.dumps(
                {
                    "violations": [asdict(v) for v in report.violations],
                    "allowed": [asdict(v) for v in report.allowed],
                    "unmapped": report.unmapped,
                    "facade": report.facade,
                },
                indent=2,
            )
        )
    else:
        for v in report.violations:
            print(f"violation (rule {v.rule}): {v.source}:{v.line} -> {v.target}")
        for v in report.allowed:
            print(f"allowed: {v.source}:{v.line} -> {v.target} ({v.note})")
        for f in report.unmapped:
            print(f"unmapped: {f}")
        for t in report.facade:
            print(f"facade includes more than its signatures need: {t}")
        summary = f"{len(report.violations)} violations, {len(report.allowed)} allowed, {len(report.unmapped)} unmapped, {len(report.facade)} facade"
        print(summary)
    return 0 if not report.violations and not report.unmapped and not report.facade else 1


if __name__ == "__main__":
    sys.exit(main())
