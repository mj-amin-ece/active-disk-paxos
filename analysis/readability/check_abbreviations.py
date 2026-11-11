#!/usr/bin/env python3
"""The abbreviation check: no abbreviation a newcomer would have to expand, as an identifier or a segment of one.

`m_ctx` hides `ctx`, `hb_arg` hides `hb`.

Usage: check_abbreviations.py [--report] [--root DIR] [DIR ...]

- no argument: the entries in `ENABLED` (`enabled.py`). They cover `include/<dir>` and `src/<dir>` recursively, the
  facade, the programs, the protocol cores, the clean programs and the example backends.
- DIR: an entry (`utils`, `backends/udp`, `examples`, `tests`, ...), checked whether enabled or not. A group of files
  can be checked this way before its entry is enabled.
- `--report`: one line per entry with the counts of the enforced and the reported words, by word, then the enforced
  hits. Exit 1 on an enforced hit: this is the gate's run.
- `--root DIR`: the repository root (the tests use a copy).

Two lists of words:

- `ABBREVIATIONS`: a whole-identifier hit fails a run (`path:line: <word> (<identifier>)`).
- `REPORTED_ABBREVIATIONS`: the further words `--report` counts.

`--report` counts the segment hits of both lists (a word inside a snake_case identifier). For an entry in
`SEGMENTS_ENFORCED` (or `HYGIENE_SEGMENTS_ENFORCED` in the environment, for the tests), the segment hits fail a run
too.

Two lists of exemptions:

- `ALLOWED` holds the words of the field (`fd`, `qp`, `mtu`), never flagged.
- `ALLOWED_IDENTIFIERS` holds the standard library and C API names whose segments are abbreviations
  (`shared_ptr`, `ptrdiff_t`): they are not the project's to rename.

Comments and string literals are stripped first. A struct field access is allowed (`->len`, `.len`: the fields of the
kernel and the headers). So is a call (`len()`: the UDP header's accessor, which mirrors `udphdr::len`).
clang-tidy cannot see these names (its minimum length is three), so this script does. `test_abbreviations.py` runs it
over the enabled entries and reports the hits of the tests.
"""

from __future__ import annotations

import argparse
import os
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).resolve().parent))
from enabled import ENABLED  # noqa: E402
from enabled import files_of as enabled_files  # noqa: E402

# `recv` and `mcast`: the public API says `receive` and `multicast`, and so does every name of the tree.
ABBREVIATIONS = frozenset({"idx", "buf", "len", "ptr", "ret", "recv", "mcast"})
REPORTED_ABBREVIATIONS = frozenset(
    {
        "ctx",
        "rmem",
        "comp",
        "aux",
        "hb",
        "arg",
        "val",
        "cnt",
        "thr",
        "rt",
        "tmp",
        "obs",
        "ts",
        "nb",
        "pct",
        "secs",
        "iso",
        "cm",
        "rep",
        "ce",
        "pred",
        "src",
        "dst",
        "cfg",
        "msg",
        "num",
        "str",
        "vec",
        "fn",
        "cb",
    }
)
ALLOWED = frozenset(
    {
        "fd",
        "rc",
        "qp",
        "cq",
        "pd",
        "mr",
        "wr",
        "id",
        "ip",
        "mtu",
        "rtt",
        "udp",
        "rdma",
        "xdp",
        "cpu",
        "nic",
        "irq",
        "mac",
        "gid",
        "lid",
        "qpn",
        "psn",
        "sge",
        "umem",
        "bpf",
        "cas",
        "abd",
        "vr",
        "argc",
        "argv",
        "errno",
        # the language's idiom for the half of a template that is not a template (`register_impl`)
        "impl",
    }
)
ALLOWED_IDENTIFIERS = frozenset(
    {
        "shared_ptr",
        "exception_ptr",
        "libbpf_print_fn_t",
        "unique_ptr",
        "weak_ptr",
        "nullptr",
        "nullptr_t",
        "intptr_t",
        "uintptr_t",
        "ptrdiff_t",
        "strlen",
        "ssize_t",
        "iovec",
        "msghdr",
        "cmsghdr",
        "sockaddr",
        "ifreq",
        "ethtool_sset_info",
        "ethtool_gstrings",
        "sched_param",
        "xdp_desc",
        "xsk_ring_prod",
        "xsk_ring_cons",
        "xsk_umem_config",
        "ibv_sge",
        "ibv_send_wr",
        "ibv_recv_wr",
        "ibv_wc",
        "ibv_qp_init_attr",
        "ibv_qp_attr",
        "ibv_mr",
        "ibv_pd",
        "ibv_cq",
        "ibv_qp",
        "ibv_ah_attr",
        "ibv_port_attr",
        "ibv_device_attr",
        "ibv_context",
        "ibv_comp_channel",
        # a template parameter pack of types, as the standard's own examples name it
        "Ts",
        # the kernel's names
        "ETH_GSTRING_LEN",
        "MSG_TRUNC",
        # libibverbs' field names
        "port_num",
        "qp_num",
        "dest_qp_num",
        "num_sge",
        "num_comp_vectors",
        "retry_cnt",
        "rnr_retry",
        "IBV_QP_RETRY_CNT",
        "ibv_destroy_comp_channel",
        # libxdp's and the kernel's names
        "XSK_RING_PROD__DEFAULT_NUM_DESCS",
        "XSK_RING_CONS__DEFAULT_NUM_DESCS",
        "MSG_DONTWAIT",
    }
)
# The words a BPF program (a `.c` source) keeps: `struct xdp_md *ctx` is how the kernel's own programs name the context.
C_ALLOWED = frozenset({"ctx"})
# The entries whose segment hits fail a run: an entry joins when every such hit in it has been renamed.
SEGMENTS_ENFORCED: list[str] = [
    "utils",
    "mem",
    "meta",
    "net",
    "discovery",
    "system",
    "backends",
    "xdp",
    "runtime",
    "commpass",
    "examples",
    "examples/protocols",
    "examples/clean",
    "examples/backends",
    "tests",
    "examples/protocols/tests",
    "examples/clean/tests",
]
# An identifier: not a field access (`->len`, `.len`), not a call (`len()`); its segments are read one by one.
IDENTIFIER = re.compile(r"(?<![\w.>])\b([A-Za-z_]\w*)\b(?!\s*\()")
COMMENTS_AND_STRINGS = re.compile(r"//[^\n]*|/\*.*?\*/|\"(?:\\.|[^\"\\])*\"|R\"\((?:.|\n)*?\)\"", re.S)


def code_of(path: Path) -> str:
    """The file without its comments and string literals (a word in prose or a message is not an identifier)."""
    # Blanked to spaces of the same length, newlines kept: a finding's line number stays the file's.
    return COMMENTS_AND_STRINGS.sub(lambda m: re.sub(r"[^\n]", " ", m.group(0)), path.read_text())


def files_of(root: Path, directories: list[str]) -> list[Path]:
    """The headers and sources of the entries, under `root` (`enabled.files_of`), the embedded BPF programs' `.c` sources
    included: their locals are named like the C++'s."""
    return list(enabled_files(root, directories))


def segments_of(identifier: str) -> list[str]:
    """The words of a snake_case identifier, the `m_` member prefix dropped, each lowered."""
    parts = [p for p in identifier.split("_") if p]
    if len(parts) > 1 and parts[0] == "m":
        parts = parts[1:]
    return [p.lower() for p in parts]


def hits(
    paths: list[Path], root: Path, words: frozenset[str] | set[str] = ABBREVIATIONS, segments: bool = False
) -> list[str]:
    """Every identifier of the files that is a word of `words`, as `path:line: word (identifier)`, in file order.

    With `segments`, an identifier with a segment in `words` is a hit too. The `ALLOWED` words and the
    `ALLOWED_IDENTIFIERS` are left alone.
    """
    found: list[str] = []
    for path in paths:
        allowed = ALLOWED | C_ALLOWED if path.suffix == ".c" else ALLOWED
        for line_number, line in enumerate(code_of(path).splitlines(), 1):
            for match in IDENTIFIER.finditer(line):
                identifier = match.group(1)
                if identifier in ALLOWED_IDENTIFIERS:
                    continue
                candidates = (
                    segments_of(identifier) if segments else [identifier]
                )  # the whole word as written: `Buf` is a segment hit
                for segment in candidates:
                    if segment in words and segment not in allowed:
                        found.append(f"{path.relative_to(root)}:{line_number}: {segment} ({identifier})")
    return found


def report(entries: list[str], root: Path) -> list[str]:
    """One line per entry: the enforced and the reported words' counts, by word."""
    from collections import Counter

    lines = []
    for entry in entries:
        paths = files_of(root, [entry])
        enforced_hits = hits(paths, root, ABBREVIATIONS)
        enforced = Counter(h.split(": ")[1].split(" ")[0] for h in enforced_hits)
        segment_hits = [
            h
            for h in hits(paths, root, ABBREVIATIONS | REPORTED_ABBREVIATIONS, segments=True)
            if h not in enforced_hits
        ]
        reported = Counter(h.split(": ")[1].split(" ")[0] for h in segment_hits)

        def fmt(c):
            return ", ".join(f"{w} {n}" for w, n in sorted(c.items()))

        lines.append(
            f"{entry}: enforced {sum(enforced.values())} ({fmt(enforced)}), reported {sum(reported.values())} ({fmt(reported)})"
        )
    return lines


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="rule 5: no abbreviation as an identifier or a segment of one")
    _ = parser.add_argument(
        "--report",
        action="store_true",
        help="the enforced and the reported words' counts per entry; exit 1 on an enforced hit (the gate's one run)",
    )
    _ = parser.add_argument("--root", type=Path, default=ROOT, help="the repository root (the tests use a copy)")
    _ = parser.add_argument("directories", nargs="*", help="entries (utils, backends/udp, examples, tests, ...)")
    options = parser.parse_args(argv)
    root = Path(options.root)
    entries = options.directories or ENABLED
    found = hits(files_of(root, entries), root)
    override = os.environ.get("HYGIENE_SEGMENTS_ENFORCED")
    segments_enforced = [e for e in override.split(",") if e] if override is not None else SEGMENTS_ENFORCED
    cleared = [e for e in entries if e in segments_enforced]
    if cleared:
        found = sorted(
            set(found) | set(hits(files_of(root, cleared), root, ABBREVIATIONS | REPORTED_ABBREVIATIONS, segments=True))
        )
    if options.report:
        # The counts of every entry, then the enforced hits themselves: what fails the run is shown, not only counted.
        for line in report(entries, root):
            print(line)
    for line in found:
        print(line)
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
