#!/usr/bin/env python3
"""The mutation testing of the Disk Paxos core of the bonus, behind its mutation table in the report.

Each mutation is one textual edit of `examples/protocols/disk_paxos_core.h`. The script applies one and
rebuilds `commpass_protocols_test` in the debug tree. It runs every `DiskPaxos*` test in a process of its own,
so a crash or a failed assertion counts as a failing test. Then it restores the core and goes on. It prints one line per
mutation: its key, the number of failing tests, its label and their names.

Usage, from the repository root after `cmake --preset debug`: python3 analysis/dp/mutate.py. The core is restored
and the test rebuilt on exit, also after an error.
"""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

CORE = Path("examples/protocols/disk_paxos_core.h")
BINARY = "./build/debug/examples/protocols/commpass_protocols_test"

# (key, label, the text replaced, its replacement); each text must occur exactly once in the core.
MUTATIONS = [
    (
        "own-block-left-out",
        "the own block is left out of the blocks seen",
        "    m_best = m_own;\n    m_max_tag_seq = Tag{m_own.value_tag}.seq();",
        "    m_best = Block<T>{};\n    m_max_tag_seq = 0;",
    ),
    (
        "higher-ballot-ignored",
        "a block with a higher ballot does not abort",
        "      m_aborting = true;",
        "      (void) 0;",
    ),
    (
        "phase-two-never-aborts",
        "only phase 1 aborts on a higher ballot",
        "    if (m_aborting) {\n      m_phase = Phase::ABORTED;",
        "    if (m_aborting && m_phase == Phase::ONE_READ) {\n      m_phase = Phase::ABORTED;",
    ),
    (
        "read-round-on-a-majority",
        "a read round closes on a majority of reads, not on every acknowledged disk",
        "    return (m_clients - 1) * m_acked.size();",
        "    return m_quorum;",
    ),
    (
        "write-round-on-one-disk",
        "a write round closes on one acknowledgement",
        "      return m_quorum;\n    }\n    return (m_clients",
        "      return 1;\n    }\n    return (m_clients",
    ),
    (
        "lowest-bal-chosen",
        "phase 1 keeps the state of the lowest bal, not the highest",
        "    if (block.bal > m_best.bal) {",
        "    if (block.bal != 0 && (m_best.bal == 0 || block.bal < m_best.bal)) {",
    ),
    (
        "apply-always-installs",
        "APPLY always installs the write (no tag rule)",
        "if (!is_write || state.tag >= tag) {",
        "if (!is_write) {",
    ),
    (
        "tag-per-attempt",
        "a write picks a new tag on every ballot",
        "if (m_is_write && m_tag == 0) {",
        "if (m_is_write) {",
    ),
]


def tests() -> list[str]:
    """The full names of the Active Disk Paxos tests of the binary."""
    listing = subprocess.run(
        [BINARY, "--gtest_list_tests", "--gtest_filter=DiskPaxos*"], capture_output=True, text=True, check=True
    ).stdout
    names, suite = [], ""
    for line in listing.splitlines():
        if not line.startswith(" "):
            suite = line.strip()
        else:
            names.append(suite + line.strip())
    return names


def failing(names: list[str]) -> list[str]:
    """The tests that fail, each run in a process of its own."""
    failed = []
    for name in names:
        done = subprocess.run(
            [BINARY, f"--gtest_filter={name}"], capture_output=True, text=True, timeout=600, check=False
        )
        if done.returncode != 0:
            failed.append(name.split(".", 1)[1])
    return failed


def build() -> None:
    """Rebuild the test binary of the debug tree."""
    subprocess.run(
        ["cmake", "--build", "--preset", "debug", "--target", "commpass_protocols_test"],
        check=True,
        capture_output=True,
    )


def main() -> int:
    """Run every mutation, then restore the core."""
    original = CORE.read_text()
    for key, _, old, _ in MUTATIONS:
        if original.count(old) != 1:
            print(f"{key}: its text occurs {original.count(old)} times in the core, not once", file=sys.stderr)
            return 1
    build()
    names = tests()
    print(f"{len(names)} tests", flush=True)
    try:
        for key, label, old, new in MUTATIONS:
            CORE.write_text(original.replace(old, new))
            build()
            failed = failing(names)
            print(f"{key}\t{len(failed)}\t{label}\t{' '.join(failed)}", flush=True)
    finally:
        CORE.write_text(original)
        build()
    return 0


if __name__ == "__main__":
    sys.exit(main())
