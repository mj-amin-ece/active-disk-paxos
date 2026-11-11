"""Command-line entry-point for the commpass CloudLab tooling.

Exposed via pyproject.toml as the `commpass-cloudlab` console script:

    commpass-cloudlab validate --preset presets/basic-apt-r320-3.json
    commpass-cloudlab validate --all
    commpass-cloudlab inventory \
        --preset   presets/basic-apt-r320-3.json \
        --manifest manifests/basic-apt-r320-3.manifest.xml \
        --output   ../ansible/inventories/basic-apt-r320-3.yaml
    commpass-cloudlab schema
"""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
from pathlib import Path

from pydantic import ValidationError

from .inventory import build_inventory, dump_yaml
from .manifest import parse_manifest
from .models import Preset

# ---------------------------------------------------------------------------
# Sub-commands
# ---------------------------------------------------------------------------


PRESETS_DIR = Path(__file__).resolve().parent.parent / "presets"
CAMPAIGNS_DIR = PRESETS_DIR / "campaigns"
# Campaigns whose preset was never committed: the page says so instead
# of recreating a file nobody can instantiate as it was.
CAMPAIGNS_WITHOUT_A_PRESET = (
    (
        "perf-utah-xl170-9-commpass",
        "The result files of two campaigns name it, a thousand files in one of them. Its nine-node xl170 shape is the one `xl170-9` describes",
    ),
    (
        "perf-utah-xl170-9mc",
        "The result files of two campaigns name it once each. It is a multicast variant of the nine-node shape",
    ),
)


def _load_preset(path: Path) -> Preset:
    with path.open() as f:
        data = json.load(f)
    return Preset.model_validate(data)


def preset_files() -> list[Path]:
    """Every preset: the developer's under presets/, then the campaigns' under presets/campaigns/."""
    return sorted(PRESETS_DIR.glob("*.json")) + sorted(CAMPAIGNS_DIR.glob("*.json"))


def branch_on_remote(repo: str, branch: str) -> str | None:
    """The reason `branch` cannot be built from `repo`, or None when it is a branch or a tag of it.

    `git ls-remote --exit-code` returns 0 (found), 2 (no such ref) or another code when the repository cannot be asked.
    That last case is no network, or no credentials for a private repository: the message is git's.
    `COMMPASS_REMOTE` in the environment stands in for every preset's repository, so a by-hand run can ask over SSH
    what the presets name over HTTPS.
    """
    repo = os.environ.get("COMMPASS_REMOTE", repo)
    run = subprocess.run(
        ["git", "ls-remote", "--exit-code", "--heads", "--tags", repo, branch],
        capture_output=True,
        text=True,
        check=False,
    )
    if run.returncode == 0:
        return None
    if run.returncode == 2:
        return f"{branch} is not a branch or tag of {repo}"
    return f"could not ask {repo} for {branch}: {run.stderr.strip() or f'git ls-remote exited {run.returncode}'}"


def cmd_validate(args: argparse.Namespace) -> int:
    paths: list[Path] = []
    if args.all:
        paths.extend(preset_files())
    if args.preset:
        paths.append(Path(args.preset))
    if not paths:
        print("error: pass --preset <path> or --all", file=sys.stderr)
        return 2

    failures = 0
    for path in paths:
        try:
            preset = _load_preset(path)
        except ValidationError as e:
            failures += 1
            print(f"FAIL {path}", file=sys.stderr)
            print(e, file=sys.stderr)
            continue
        except (OSError, json.JSONDecodeError) as e:
            failures += 1
            print(f"FAIL {path}: {e}", file=sys.stderr)
            continue
        parent = path.resolve().parent
        if parent == CAMPAIGNS_DIR.resolve() and not preset.served:
            failures += 1
            print(f"FAIL {path}: a campaign preset names the campaign it served (the `served` field)", file=sys.stderr)
            continue
        if parent == PRESETS_DIR.resolve() and preset.served:
            failures += 1
            print(
                f"FAIL {path}: a developer's preset served no campaign: move it to presets/campaigns/ or drop `served`",
                file=sys.stderr,
            )
            continue
        if args.remote and (reason := branch_on_remote(preset.params.commpass_repo, preset.params.commpass_branch)):
            failures += 1
            print(f"FAIL {path}: {reason}", file=sys.stderr)
            continue
        print(f"ok   {path}  ({preset.name})")
    return 0 if failures == 0 else 1


def _short_image(urn: str) -> str:
    return urn.rsplit("//", 1)[-1]


def presets_page() -> str:
    """The presets page (docs/internal/getting-started/presets.md): the developer's presets, the campaigns with what
    each served, the campaigns without a preset."""
    lines = [
        "# Presets",
        "",
        '!!! info "Source of truth"',
        "    `cloudlab/presets/*.json` (the cluster shapes for development), `cloudlab/presets/campaigns/*.json` (the",
        "    campaigns of the paper and the thesis, each with the study it served), `cloudlab/tools/models.py` (the",
        "    schema). This page is generated by `just presets` (`commpass-cloudlab presets`).",
        "    `cloudlab/tests/test_presets.py` pins the page to the generator, so edit the presets, not the page.",
        "",
        "A preset is a cluster shape the CloudLab profile instantiates: the hardware, the node count, the image and the",
        "branch a bootstrapping node builds. [CloudLab](cloudlab.md) explains the flow from a preset to an inventory.",
        "`just validate` checks every preset offline. `just validate-remote` also asks the repository of each preset",
        "whether its branch or tag exists.",
        "",
        "## The developer's presets (`cloudlab/presets/`)",
        "",
        "| Preset | Cluster | Hardware | Nodes | Image | Branch | Build | For |",
        "|---|---|---|---|---|---|---|---|",
    ]
    for path in sorted(PRESETS_DIR.glob("*.json")):
        p = _load_preset(path)
        lines.append(
            f"| `{p.name}` | {p.cluster_hint} | {p.params.hardware} | {p.params.node_count} | {_short_image(p.params.os_image)} | `{p.params.commpass_branch}` | {p.params.build_preset} | {p.use_for} |"
        )
    lines += [
        "",
        "## The campaigns (`cloudlab/presets/campaigns/`)",
        "",
        "The shapes the figures of the paper and the thesis were measured on, kept as they were run. The branch a",
        "campaign names is the one of its time, not a branch to build today. The last column says which study a",
        "preset served. The campaigns' result files are kept outside this repository.",
        "",
        "| Preset | Cluster | Hardware | Nodes | Image | Branch | Served |",
        "|---|---|---|---|---|---|---|",
    ]
    for path in sorted(CAMPAIGNS_DIR.glob("*.json")):
        p = _load_preset(path)
        lines.append(
            f"| `{p.name}` | {p.cluster_hint} | {p.params.hardware} | {p.params.node_count} | {_short_image(p.params.os_image)} | `{p.params.commpass_branch}` | {p.served} |"
        )
    lines += ["", "## Campaigns without a preset in the tree", ""]
    for name, note in CAMPAIGNS_WITHOUT_A_PRESET:
        lines.append(f"- `{name}`: {note}.")
    return "\n".join(lines) + "\n"


def cmd_presets(args: argparse.Namespace) -> int:
    page = presets_page()
    if args.output:
        Path(args.output).write_text(page)
        print(f"wrote {args.output}", file=sys.stderr)
    else:
        sys.stdout.write(page)
    return 0


def cmd_inventory(args: argparse.Namespace) -> int:
    preset = _load_preset(Path(args.preset))
    nodes = parse_manifest(args.manifest)
    inv = build_inventory(
        nodes,
        preset,
        base_dir=args.base_dir,
        cluster_interface=args.cluster_interface,
        ansible_user=args.ansible_user,
    )
    yaml = dump_yaml(inv, preset_name=preset.name, description=preset.description)
    if args.output:
        out_path = Path(args.output)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(yaml)
        print(f"wrote {len(inv.hosts)} nodes to {out_path}", file=sys.stderr)
    else:
        sys.stdout.write(yaml)
    return 0


def cmd_schema(args: argparse.Namespace) -> int:
    schema = Preset.model_json_schema()
    text = json.dumps(schema, indent=2) + "\n"  # a text file ends with a newline; the hooks ask for it
    if args.output:
        Path(args.output).write_text(text)
        print(f"wrote schema to {args.output}", file=sys.stderr)
    else:
        sys.stdout.write(text)
    return 0


# ---------------------------------------------------------------------------
# Argument parsing
# ---------------------------------------------------------------------------


def cmd_matrix(args: argparse.Namespace) -> int:
    from tools import matrix

    verdicts = matrix.run_matrix(
        args.tier,
        args.inventory,
        Path(args.caps_dir),
        Path(args.logdir),
        Path(args.out),
        ansible_dir=Path(args.ansible_dir),
        only=args.only,
    )
    failed = sum(1 for v in verdicts if v.status == "fail")
    warned = sum(1 for v in verdicts if v.status == "warn")
    print(f"wrote {args.out}: {len(verdicts)} cells, {failed} failed, {warned} warnings")
    # A failed cell fails the command: `just vm-matrix` is the per-change gate
    # (spec section 3.1), so a regression must not exit 0.
    return 1 if failed else 0


def cmd_fold_accept(args: argparse.Namespace) -> int:
    from tools import fold_accept

    try:
        reference = fold_accept.merge_runs([fold_accept.load_result_lines(Path(p)) for p in args.reference])
        candidate = fold_accept.merge_runs([fold_accept.load_result_lines(Path(p)) for p in args.candidate])
    except (ValueError, OSError) as e:
        print(e)
        return 2
    diffs = fold_accept.compare(reference, candidate)
    for d in diffs:
        print(d)
    if diffs:
        print(f"refused: {len(diffs)} difference(s) in the record shapes")
        return 1
    print(fold_accept.summary(reference))
    return 0


def cmd_compare(args: argparse.Namespace) -> int:
    from tools import compare

    renames = dict(r.split("=", 1) for r in args.rename or [])
    code, lines = compare.compare(
        Path(args.before).read_text(),
        Path(args.after).read_text(),
        renames,
        args.force,
        set(getattr(args, "new", None) or []),
    )
    print("\n".join(lines))
    return code


def cmd_results_assemble(args: argparse.Namespace) -> int:
    from tools import results

    raw = {host: results.HostOutput(**v) for host, v in json.loads(Path(args.raw).read_text()).items()}
    variables = (
        {k: results.as_text(v) for k, v in json.loads(Path(args.variables).read_text()).items()}
        if args.variables
        else {}
    )
    probes = (
        {host: results.Probes(**v) for host, v in json.loads(Path(args.probes).read_text()).items()}
        if args.probes
        else None
    )
    r = results.assemble(
        raw,
        tier=args.tier,
        play=args.play,
        variables=variables,
        started=args.started,
        finished=args.finished,
        caps_dir=Path(args.caps_dir) if args.caps_dir else None,
        repo=Path(args.repo) if args.repo else results.REPO_ROOT,
        probes=probes,
    )
    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(r.model_dump_json(by_alias=True, indent=2) + "\n")
    print(f"wrote {out}: {len(r.records)} records from {len(r.raw)} hosts")
    return 0


def cmd_results_summarize(args: argparse.Namespace) -> int:
    from tools import results

    try:
        r = results.load(Path(args.file))
    except (ValueError, OSError) as e:
        print(e)
        return 2
    tables = results.summarize(r, args.family)
    if not tables:
        print(f"no {args.family + ' ' if args.family else ''}records in {args.file}")
        return 0
    for i, (family, rows) in enumerate(tables.items()):
        if len(tables) > 1 or not args.csv:
            print(("\n" if i else "") + f"## {family}")
        print(results.render_csv(rows) if args.csv else results.render_table(rows), end="")
    return 0


def cmd_results_validate(args: argparse.Namespace) -> int:
    from tools import results

    try:
        r = results.load(Path(args.file))
    except (ValueError, OSError) as e:
        print(e)
        return 2
    print(f"valid: schema {r.schema_version}, {len(r.records)} records, {len(r.raw)} hosts, {len(r.nodes)} nodes")
    return 0


def cmd_results_schema(args: argparse.Namespace) -> int:
    from tools import results

    text = results.schema_json()
    if args.output:
        Path(args.output).write_text(text)
    else:
        print(text, end="")
    return 0


def _build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="commpass-cloudlab",
        description="Tooling for commpass CloudLab experiments.",
    )
    sub = p.add_subparsers(dest="cmd", required=True)

    pv = sub.add_parser("validate", help="Validate one or all preset files against the Pydantic schema.")
    pv.add_argument("--preset", help="path to a single preset JSON file")
    pv.add_argument(
        "--all",
        action="store_true",
        help="validate every preset under cloudlab/presets/ and cloudlab/presets/campaigns/",
    )
    pv.add_argument(
        "--remote",
        action="store_true",
        help="also ask each preset's repository whether its branch or tag exists (git ls-remote; COMMPASS_REMOTE "
        "in the environment stands in for the repository, e.g. an SSH URL of a private one)",
    )
    pv.set_defaults(func=cmd_validate)

    pp = sub.add_parser(
        "presets",
        help="Print the presets page (docs/internal/getting-started/presets.md): the developer's presets, the campaigns and what each served.",
    )
    pp.add_argument("--output", help="write the page to this path instead of stdout")
    pp.set_defaults(func=cmd_presets)

    pi = sub.add_parser("inventory", help="Generate an Ansible inventory from a manifest + preset.")
    pi.add_argument("--preset", required=True, help="path to preset JSON")
    pi.add_argument("--manifest", required=True, help="path to manifest XML")
    pi.add_argument("--output", help="write to this path instead of stdout")
    pi.add_argument("--base-dir", default="/local/commpass", help="base_dir on each node (default: /local/commpass)")
    pi.add_argument(
        "--cluster-interface",
        default=None,
        help="override cluster_interface (default: detect from manifest's "
        "experimental-interface client_id, e.g. 'interface-1' or 'if-experimental')",
    )
    pi.add_argument(
        "--ansible-user",
        default=None,
        help="override ansible_user. Default precedence: this flag -> "
        "$COMMPASS_CLOUDLAB_USER -> $USER -> single login in manifest -> "
        "sorted-first with a warning.",
    )
    pi.set_defaults(func=cmd_inventory)

    ps = sub.add_parser("schema", help="Emit the JSON Schema for the Preset model.")
    ps.add_argument("--output", help="write to this path instead of stdout")
    ps.set_defaults(func=cmd_schema)

    pm = sub.add_parser("matrix", help="Run the scenario matrix on a tier and write its Markdown.")
    pm.add_argument("--tier", required=True, help="vm | <preset name>; selects per-tier overrides")
    pm.add_argument(
        "--inventory",
        required=True,
        action="append",
        help="inventory path relative to ansible/ (repeatable; the VM passes two)",
    )
    pm.add_argument("--caps-dir", required=True, help="directory of capabilities.yaml probes")
    pm.add_argument("--logdir", required=True, help="directory for per-cell logs")
    pm.add_argument("--out", required=True, help="Markdown file to write (its directory is created)")
    pm.add_argument("--only", default=None, help="regex over 'scenario [backend]' to run a subset")
    pm.add_argument("--ansible-dir", default="../ansible", help="directory holding ansible.cfg")
    pm.set_defaults(func=cmd_matrix)

    pf = sub.add_parser("fold-accept", help="Compare the record shapes of two runs of one play, one per program.")
    pf.add_argument(
        "--reference",
        required=True,
        action="append",
        help="the result file of a run of the reference program (repeatable: several runs are merged, for a racy record family)",
    )
    pf.add_argument(
        "--candidate",
        required=True,
        action="append",
        help="the result file of a run of the candidate program (repeatable, merged like --reference)",
    )
    pf.set_defaults(func=cmd_fold_accept)

    pc = sub.add_parser(
        "compare",
        help="Compare two scenario-matrix files cell by cell; refuse when the node states differ.",
    )
    pc.add_argument("--before", required=True, help="the earlier matrix file: a saved copy of the tier's")
    pc.add_argument("--after", required=True, help="the later matrix file")
    pc.add_argument(
        "--rename",
        action="append",
        default=[],
        metavar="OLD=NEW",
        help="a renamed cell, as 'old scenario [backend]=new scenario [backend]' (repeatable)",
    )
    pc.add_argument(
        "--new",
        action="append",
        default=[],
        metavar="'SCENARIO [BACKEND]'",
        help="a cell this tree adds (repeatable): absent before and pass after, it is listed, not a difference",
    )
    pc.add_argument("--force", action="store_true", help="compare the cells even when the node states differ")
    pc.set_defaults(func=cmd_compare)

    pr = sub.add_parser(
        "results",
        help="The result file of a run (schema 1): assemble one, summarize or validate one, print the schema.",
    )
    rs = pr.add_subparsers(dest="results_cmd", required=True)
    ra = rs.add_parser(
        "assemble", help="Write a result file from the role's raw output map (the commpass_run role's write step)."
    )
    ra.add_argument("--raw", required=True, help="JSON {host: {stdout, stderr, rc}}")
    ra.add_argument("--out", required=True, help="the result file to write (its directory is created)")
    ra.add_argument("--tier", required=True)
    ra.add_argument("--play", required=True)
    ra.add_argument("--variables", default=None, help="JSON file of the play's variables (never the argument list)")
    ra.add_argument("--probes", default=None, help="JSON {host: {cpu_before, cpu_after, ntp}}")
    ra.add_argument("--started", required=True, help="ISO 8601 UTC")
    ra.add_argument("--finished", required=True, help="ISO 8601 UTC")
    ra.add_argument("--caps-dir", default=None, help="the capabilities probes' directory (.matrix/<tier>/caps)")
    ra.add_argument("--repo", default=None, help="the tree whose commit the file records (default: this checkout)")
    ra.set_defaults(func=cmd_results_assemble)
    rsu = rs.add_parser("summarize", help="Print the records of a result file, one table per family.")
    rsu.add_argument("file")
    rsu.add_argument("--family", default=None, metavar="PREFIX", help="one record family (e.g. VR-RESULT)")
    rsu.add_argument("--csv", action="store_true", help="CSV instead of an aligned table")
    rsu.set_defaults(func=cmd_results_summarize)
    rv = rs.add_parser("validate", help="Check a result file against the schema; exit 2 and the reason otherwise.")
    rv.add_argument("file")
    rv.set_defaults(func=cmd_results_validate)
    rsc = rs.add_parser(
        "schema", help="Print the result file's JSON Schema (cloudlab/results/schema.json must equal it)."
    )
    rsc.add_argument("--output", help="write to this path instead of stdout")
    rsc.set_defaults(func=cmd_results_schema)

    return p


def main(argv: list[str] | None = None) -> int:
    args = _build_parser().parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main())
