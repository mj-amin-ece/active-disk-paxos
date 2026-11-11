"""Fold acceptance: one program may replace another only once it reproduces the other's record lines on the VM.

Two runs of the same play, one per program, write their result files (`tools.results`: one per run, every host's raw
output in `raw`). `compare` reports every difference, over the whole run, in three things:

- the record *shapes* (prefix and ordered keys, `tools.records.common.Record.shape`);
- the record families present;
- the `variant=` token the analysis scripts key on.

Values, counts and the non-record banner lines are not compared: they vary run to run.
"""

from __future__ import annotations

from collections import Counter
from pathlib import Path

from tools import results
from tools.records.common import records, shapes

TOKEN_PREFIXES = ("FD-CONFIG", "FD-GAP-HIST", "FD-FP-SUMMARY")


def load_result_lines(results_file: Path) -> dict[str, list[str]]:
    """Every host's raw stdout of a result file, as lines (`results.load` refuses anything that is not a schema-1 result file)."""
    r = results.load(Path(results_file))
    return {host: output.stdout.splitlines() for host, output in r.raw.items()}


def merge_runs(runs: list[dict[str, list[str]]]) -> dict[str, list[str]]:
    """Several runs of one program as one: the lines of each host concatenated over the runs.

    A run prints some record families only when a race goes one way (an all-to-all
    detector's FD-SUSPECT or FD-FAILURE-RECV). Such a family is a property of the program:
    the union over a few runs shows it and a single run may miss it.
    """
    out: dict[str, list[str]] = {}
    for run in runs:
        for host, lines in run.items():
            out.setdefault(host, []).extend(lines)
    return out


def _families(lines: list[str]) -> Counter[str]:
    return Counter(r.prefix for r in records(lines))


def _tokens(lines: list[str]) -> dict[str, set[str]]:
    out: dict[str, set[str]] = {}
    for r in records(lines):
        if r.prefix in TOKEN_PREFIXES and r.has("variant"):
            out.setdefault(r.prefix, set()).add(r.get("variant"))
    return out


def compare(reference: dict[str, list[str]], candidate: dict[str, list[str]]) -> list[str]:
    """Every difference between the two runs' record shapes; empty when the candidate is accepted.

    The shapes, the record families and the variant tokens are compared over
    the whole run (the union over hosts), not host by host. The survivors of an
    all-to-all detector race: which of them prints FD-SUSPECT and which
    FD-FAILURE-RECV differs run to run. The set of hosts must match.
    """
    diffs: list[str] = []
    for host in sorted(set(reference) - set(candidate)):
        diffs.append(f"{host}: no candidate output")
    for host in sorted(set(candidate) - set(reference)):
        diffs.append(f"{host}: no reference output")
    reference_lines = [line for lines in reference.values() for line in lines]
    candidate_lines = [line for lines in candidate.values() for line in lines]
    ls, fs = shapes(reference_lines), shapes(candidate_lines)
    for s in sorted(ls - fs):
        diffs.append(f"reference shape missing from the candidate: {s}")
    for s in sorted(fs - ls):
        diffs.append(f"shape the reference never printed: {s}")
    lf, ff = _families(reference_lines), _families(candidate_lines)
    for prefix in sorted(set(lf) - set(ff)):
        diffs.append(f"record family missing from the candidate: {prefix}")
    for prefix in sorted(set(ff) - set(lf)):
        diffs.append(f"record family the reference never printed: {prefix}")
    lt, ft = _tokens(reference_lines), _tokens(candidate_lines)
    for prefix in sorted(set(lt) & set(ft)):
        if lt[prefix] != ft[prefix]:
            diffs.append(
                f"{prefix} variant token differs: reference {sorted(lt[prefix])}, candidate {sorted(ft[prefix])}"
            )
    return diffs


def summary(reference: dict[str, list[str]]) -> str:
    hosts = len(reference)
    n_shapes = len({s for lines in reference.values() for s in shapes(lines)})
    return f"accepted: {hosts} hosts, {n_shapes} record shapes reproduced"
