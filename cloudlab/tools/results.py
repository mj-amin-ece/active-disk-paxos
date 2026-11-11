"""The result file of a benchmark run.

One JSON file per run, written by the `commpass_run` role through `results assemble`. It holds:

- the run (when, which tier and play, the variables, the commit of the tree that ran);
- the nodes' probed state (the capabilities probe's facts);
- every record line of every host parsed (`tools.records`);
- the raw output.

`results summarize` prints the records a figure reads; `results validate`
checks a file; `results schema` prints the JSON Schema the committed
`cloudlab/results/schema.json` must equal. `docs/internal/reference/results.md`
is the page.
"""

from __future__ import annotations

import csv
import io
import json
import subprocess
from collections.abc import Iterable
from pathlib import Path

from pydantic import BaseModel, ConfigDict, Field

from tools.records.common import records

SCHEMA_VERSION = 1
REPO_ROOT = Path(__file__).resolve().parents[2]


class HostOutput(BaseModel):
    """What one host printed: the foreground program's stdout and stderr with its exit code, or a background log as stdout."""

    stdout: str
    stderr: str = ""
    rc: int | None = None


class Probes(BaseModel):
    """The role's optional snapshots around the run (`run_probes`)."""

    cpu_before: str | None = None
    cpu_after: str | None = None
    ntp: str | None = None


class Node(BaseModel):
    """A host's state as the capabilities probe recorded it (`HostCaps`' fields)."""

    name: str
    interface: str
    driver: str
    kernel: str
    rx_queues: int
    tune_state: str
    ipoib: bool = False
    tuning: dict[str, str] = Field(default_factory=dict)


class RecordLine(BaseModel):
    """One record line: the host that printed it, its prefix, its fields in print order."""

    host: str
    prefix: str
    fields: dict[str, str]


class Run(BaseModel):
    started: str  # ISO 8601, UTC
    finished: str
    tier: str
    play: str
    variables: dict[str, str]
    commit: str  # git describe --tags --always, without the -dirty suffix
    dirty: bool


class Result(BaseModel):
    model_config = ConfigDict(populate_by_name=True)
    schema_version: int = Field(default=SCHEMA_VERSION, alias="schema")
    run: Run
    nodes: list[Node]
    records: list[RecordLine]
    raw: dict[str, HostOutput]
    probes: dict[str, Probes] = Field(default_factory=dict)


def as_text(value: object) -> str:
    """A variable's value as the string the result file records.

    A bool is `true`/`false` (what the matrix passes and what `-e` of a play carries, never the `False` of Python).
    None is empty, anything else is `str()`.
    """
    if isinstance(value, bool):
        return "true" if value else "false"
    if value is None:
        return ""
    return str(value)


def describe_commit(repo: Path) -> tuple[str, bool]:
    """`git describe --tags --always --dirty` of the tree at `repo`, the -dirty suffix split off; ("unknown", False) outside a repository."""
    r = subprocess.run(
        ["git", "-C", str(repo), "describe", "--tags", "--always", "--dirty"],
        capture_output=True,
        text=True,
        check=False,
    )
    if r.returncode != 0:
        return "unknown", False
    text = r.stdout.strip()
    if text.endswith("-dirty"):
        return text[: -len("-dirty")], True
    return text, False


def nodes_from_caps(caps_dir: Path | None, hosts: Iterable[str]) -> list[Node]:
    """The hosts' `<caps_dir>/<host>.json` probes that exist, in the hosts' order; [] without a directory."""
    out: list[Node] = []
    if caps_dir is None:
        return out
    for host in hosts:
        p = Path(caps_dir) / f"{host}.json"
        if not p.is_file():
            continue
        d = json.loads(p.read_text())
        out.append(
            Node(
                name=d["name"],
                interface=d["iface"],
                driver=d["driver"],
                kernel=d["kernel"],
                rx_queues=int(d.get("rx_queues", 0)),
                tune_state=str(d.get("tune_state", "unknown")),
                ipoib=bool(d.get("ipoib", False)),
                tuning={k: str(v) for k, v in dict(d.get("tuning", {})).items()},
            )
        )
    return out


def parse_records(raw: dict[str, HostOutput]) -> list[RecordLine]:
    """Every record of every host, stdout then stderr, in the raw map's order."""
    out: list[RecordLine] = []
    for host, output in raw.items():
        for text in (output.stdout, output.stderr):
            for r in records(text.splitlines()):
                out.append(RecordLine(host=host, prefix=r.prefix, fields=dict(r.fields)))
    return out


def assemble(
    raw: dict[str, HostOutput],
    *,
    tier: str,
    play: str,
    variables: dict[str, str],
    started: str,
    finished: str,
    caps_dir: Path | None,
    repo: Path,
    probes: dict[str, Probes] | None = None,
) -> Result:
    commit, dirty = describe_commit(repo)
    run = Run(
        started=started,
        finished=finished,
        tier=tier,
        play=play,
        variables={k: as_text(v) for k, v in variables.items()},
        commit=commit,
        dirty=dirty,
    )
    return Result(
        run=run, nodes=nodes_from_caps(caps_dir, raw.keys()), records=parse_records(raw), raw=raw, probes=probes or {}
    )


def load(path: Path) -> Result:
    """A result file; refuses anything else by name (the plays' JSON before this schema has no `schema` field)."""
    data = json.loads(Path(path).read_text())
    if not isinstance(data, dict) or "schema" not in data:
        raise ValueError(f"not a result file (no 'schema' field): {path}")
    if data["schema"] != SCHEMA_VERSION:
        raise ValueError(f"result schema {data['schema']} is not {SCHEMA_VERSION}: {path}")
    return Result.model_validate(data)


def summarize(result: Result, family: str | None = None) -> dict[str, list[list[str]]]:
    """Per record family present (or the one asked, when present): a table whose header is `host` then the union of the family's keys in first-seen order, one row per record."""
    families: dict[str, list[RecordLine]] = {}
    for rec in result.records:
        if family is None or rec.prefix == family:
            families.setdefault(rec.prefix, []).append(rec)
    tables: dict[str, list[list[str]]] = {}
    for prefix, recs in families.items():
        keys: list[str] = []
        for rec in recs:
            for k in rec.fields:
                if k not in keys:
                    keys.append(k)
        rows = [["host", *keys]]
        for rec in recs:
            rows.append([rec.host, *(rec.fields.get(k, "") for k in keys)])
        tables[prefix] = rows
    return tables


def render_table(rows: list[list[str]]) -> str:
    widths = [max(len(r[i]) for r in rows) for i in range(len(rows[0]))]
    return "\n".join("  ".join(cell.ljust(widths[i]) for i, cell in enumerate(r)).rstrip() for r in rows) + "\n"


def render_csv(rows: list[list[str]]) -> str:
    buf = io.StringIO()
    csv.writer(buf, lineterminator="\n").writerows(rows)
    return buf.getvalue()


def schema_json() -> str:
    return json.dumps(Result.model_json_schema(by_alias=True), indent=2, sort_keys=True) + "\n"
