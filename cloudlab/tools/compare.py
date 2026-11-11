"""Compare two scenario-matrix files (what `just matrix` writes for a tier) cell by cell.

Two matrices are comparable only when their hosts ran in the same state:

- the same RX queue count;
- the same tune-state class (`stock` and `default` are one class: default is the recorded stock state put back);
- when both files carry the node-tuning table, the same MTU, governor, coalescing and socket buffers.

Otherwise `compare` refuses (exit 2) unless --force, which prints the state differences and compares anyway.
A file without the node-state columns is refused by name.
So is a host whose state a file does not know (`unknown`, or RX queues 0 from an old probe).
The node-tuning table is read by its header, so files with more columns compare on the ones they share.
Renamed cells map with `--rename "old key=new key"` (a key is `scenario [backend]`).
A rename naming a cell absent from both files is refused, since a typo would otherwise compare nothing and report
"identical".

An added cell is declared with `--new "scenario [backend]"` (repeatable).
Declared, absent from the earlier file and `pass` or `unsupported` in the later one, it is listed under
"New cells (declared)" and is not a difference.
A tier's unsupported is its statement about itself, not a failed run.
Undeclared it is a difference, and so is a declared one that failed.
A declaration naming a cell the earlier file has is refused, like a bad rename.

Exit 0: every shared cell has the same status; 1: a cell differs or is in one file only
(listed); 2: refused. The output is Markdown, so a milestone can paste it into the
closing document.
"""

from __future__ import annotations

import re
from dataclasses import dataclass, field

from tools.matrix import tune_class


@dataclass(frozen=True)
class HostState:
    rx_queues: int
    tune_class: str
    tuning: dict[str, str] = field(default_factory=dict)


@dataclass
class Matrix:
    when: str
    hosts: dict[str, HostState]
    cells: dict[str, str]


def _table(text: str, heading: str) -> list[list[str]]:
    """The rows of the Markdown table under `heading` (header row first), [] when the section is absent."""
    start = text.find(f"\n{heading}\n")
    if start < 0:
        return []
    rows: list[list[str]] = []
    for line in text[start + len(heading) + 2 :].splitlines():
        if line.startswith("## "):
            break
        if line.startswith("| ") and "---" not in line:
            rows.append([c.strip() for c in line.strip().strip("|").split("|")])
    return rows


def parse(text: str) -> Matrix:
    m = re.search(r"^Run on (\S+?)\.", text, re.M)
    when = m.group(1) if m else "?"
    hosts_rows = _table(text, "## Hosts")
    if not hosts_rows or "RX queues" not in hosts_rows[0] or "tune state" not in hosts_rows[0]:
        raise ValueError(
            "no node-state columns (RX queues, tune state) in the hosts table: a file without them is not comparable"
        )
    header = hosts_rows[0]
    rx_i, state_i = header.index("RX queues"), header.index("tune state")
    tuning_rows = _table(text, "## Node tuning")
    # keyed by the table's own header (lower-cased), so a file with more columns compares on the shared ones
    tuning = (
        {row[0]: dict(zip([h.lower() for h in tuning_rows[0][1:]], row[1:], strict=False)) for row in tuning_rows[1:]}
        if tuning_rows
        else {}
    )
    hosts = {
        row[0]: HostState(int(row[rx_i] or 0), tune_class(row[state_i]), tuning.get(row[0], {}))
        for row in hosts_rows[1:]
    }
    cells = {f"{row[0]} [{row[1]}]": row[2] for row in _table(text, "## Cells")[1:]}
    return Matrix(when, hosts, cells)


def state_differences(before: Matrix, after: Matrix) -> list[str]:
    out: list[str] = []
    for host in sorted(set(before.hosts) & set(after.hosts)):
        a, b = before.hosts[host], after.hosts[host]
        if a.rx_queues != b.rx_queues:
            out.append(f"{host}: RX queues {a.rx_queues} before, {b.rx_queues} after")
        if a.tune_class != b.tune_class:
            out.append(f"{host}: tune state {a.tune_class} before, {b.tune_class} after")
        for key in a.tuning:
            if key in b.tuning and a.tuning[key] != b.tuning[key]:
                out.append(f"{host}: {key} {a.tuning[key]} before, {b.tuning[key]} after")
    return out


def unknown_states(before: Matrix, after: Matrix) -> list[str]:
    """Hosts whose state one file does not know: a probe that could not read the state file, or an old probe (RX queues 0)."""
    out: list[str] = []
    for host in sorted(set(before.hosts) & set(after.hosts)):
        for side, m in (("before", before), ("after", after)):
            h = m.hosts[host]
            if h.tune_class == "unknown":
                out.append(f"{host}: tune state unknown ({side})")
            if h.rx_queues == 0:
                out.append(f"{host}: RX queues 0, no channel information or an old probe ({side})")
    return out


def compare(
    before_text: str,
    after_text: str,
    renames: dict[str, str],
    force: bool,
    new: set[str] | frozenset[str] = frozenset(),
) -> tuple[int, list[str]]:
    try:
        before, after = parse(before_text), parse(after_text)
    except ValueError as e:
        return 2, [f"refused: {e}"]
    for old, renamed in renames.items():
        if old not in before.cells and renamed not in after.cells:
            return 2, [f"refused: the rename {old!r} -> {renamed!r} names a cell absent from both files"]
    cells_before = {renames.get(k, k): v for k, v in before.cells.items()}
    for key in sorted(new):
        if key in cells_before:
            return 2, [f"refused: the new cell {key!r} is in the earlier file already"]
    declared = sorted(k for k in new if k not in cells_before and after.cells.get(k) in ("pass", "unsupported"))
    cells_after = {k: v for k, v in after.cells.items() if k not in declared}
    lines = [f"Before: {before.when}. After: {after.when}.", ""]
    if declared:
        lines += ["New cells (declared):", ""] + [f"- {k}: {after.cells[k]}" for k in declared] + [""]
    states = state_differences(before, after)
    if states:
        lines += ["Node state differs:", ""] + [f"- {s}" for s in states] + [""]
        if not force:
            return 2, [*lines, "refused: the matrices ran in different node states (--force compares anyway)"]
    unknown = unknown_states(before, after)
    if unknown:
        lines += ["Node state unknown:", ""] + [f"- {u}" for u in unknown] + [""]
        if not force:
            return 2, [
                *lines,
                "refused: a node state one file does not know cannot be compared (--force compares anyway)",
            ]
    diffs = [
        (k, cells_before.get(k, "(absent)"), cells_after.get(k, "(absent)"))
        for k in sorted(set(cells_before) | set(cells_after))
        if cells_before.get(k, "(absent)") != cells_after.get(k, "(absent)")
    ]
    if not diffs:
        return 0, [*lines, f"identical: {len(after.cells)} cells, every status the same."]
    lines += ["| cell | before | after |", "|---|---|---|"] + [f"| {k} | {a} | {b} |" for k, a, b in diffs]
    lines.append(f"\n{len(diffs)} cell(s) differ out of {len(set(cells_before) | set(cells_after))}.")
    return 1, lines
