#!/usr/bin/env python3
"""The mutation testing of the Active Disk Paxos core, behind the mutation table of the report.

Each mutation is one textual edit of `examples/protocols/active_disk_paxos_core.h`. The script applies one and
rebuilds `commpass_protocols_test` in the debug tree. It runs every `ActiveDiskPaxos*` test in a process of its own,
so a crash or a failed assertion counts as a failing test. Then it restores the core and goes on. It prints one line per
mutation: its key, the number of failing tests, its label and their names.

Usage, from the repository root after `cmake --preset debug`: python3 analysis/adp/mutate.py. The core is restored
and the test rebuilt on exit, also after an error.
"""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

CORE = Path("examples/protocols/active_disk_paxos_core.h")
BINARY = "./build/debug/examples/protocols/commpass_protocols_test"

# (key, label, the text replaced, its replacement); each text must occur exactly once in the core.
MUTATIONS = [
    (
        "apply-always-installs",
        "APPLY always installs the write (no tag rule)",
        "if (!is_write || state.tag >= tag) {",
        "if (!is_write) {",
    ),
    (
        "write-ignores-read-rank",
        "rr-write ignores a higher read rank",
        "return slot.read_rank <= rank && slot.write_rank < rank;",
        "return slot.write_rank < rank;",
    ),
    (
        "read-keeps-last-answer",
        "rr-read keeps the last answer, not the highest write rank",
        "if (!m_answered_any || slot.write_rank > m_best_write_rank) {",
        "if (true) {",
    ),
    ("survey-always-accepts", "the fast read always accepts its survey", "if (m_survey_agrees) {", "if (true) {"),
    (
        "failed-read-cas-answers",
        "a failed rr-read swap counts as answered",
        "if (!rules::read_answered(observed, m_rank)) {\n        return;",
        "if (false) {\n        return;",
    ),
    (
        "tag-per-attempt",
        "a write picks a new tag on every attempt",
        "if (m_is_write && m_tag == 0) {",
        "if (m_is_write) {",
    ),
    (
        "retry-is-ack",
        "an rr-write swap that missed counts as an ack",
        "case Verdict::RETRY: return;",
        "case Verdict::RETRY: mark_write_done(replica); return;",
    ),
    (
        "nack-ignored",
        "an rr-write refusal is ignored",
        "        mark_write_done(replica);\n        m_refused = true;",
        "        mark_write_done(replica);",
    ),
    (
        "rank-ignores-seen",
        "a rank ignores the ranks seen on the slots",
        "std::max(m_floors.rank_counter, m_floors.seen_rank_counter) + margin",
        "m_floors.rank_counter + margin",
    ),
    (
        "no-tag-floor",
        "a tag ignores the handle's own last tag",
        "std::max(m_floors.tag_seq, m_max_tag_seq) + 1",
        "m_max_tag_seq + 1",
    ),
    (
        "no-landing-prediction",
        "no landing prediction",
        "      if (m_in_flight[replica]) {\n        m_known[replica] = desired_slot",
        "      if (false) {\n        m_known[replica] = desired_slot",
    ),
    (
        "refresh-unsettled",
        "a refresh also past an unsettled slot",
        "if (settled_competition() && m_refreshes < MAX_REFRESHES) {",
        "if (m_refreshes < MAX_REFRESHES) {",
    ),
    (
        "no-refresh-cap",
        "refreshes without a cap",
        "if (settled_competition() && m_refreshes < MAX_REFRESHES) {",
        "if (settled_competition()) {",
    ),
    ("no-catch-up", "no catch-up after a backoff", "if (m_after_backoff) {", "if (false) {"),
    (
        "catch-up-margin-one",
        "a catch-up only one counter above what it saw",
        "begin_attempt(CATCH_UP_MARGIN);",
        "begin_attempt();",
    ),
    (
        "catch-up-always",
        "a catch-up on every doomed attempt, not only after a backoff",
        "m_after_backoff = m_phase == Phase::ABORTED;",
        "m_after_backoff = true;",
    ),
    (
        "catch-up-flag-kept",
        "the catch-up flag is never cleared: several catch-ups per backoff",
        "m_after_backoff = m_phase == Phase::ABORTED;",
        "m_after_backoff = m_after_backoff || m_phase == Phase::ABORTED;",
    ),
    (
        "refreshes-without-catch-ups",
        "the refresh count leaves the catch-ups out",
        "return m_refreshes + m_catch_ups;",
        "return m_refreshes;",
    ),
    (
        "doomed-goes-on",
        "a doomed attempt still sends its write round",
        "if (m_phase == Phase::RANKED_READ && doomed()) {",
        "if (false) {",
    ),
]


def tests() -> list[str]:
    """The full names of the Active Disk Paxos tests of the binary."""
    listing = subprocess.run(
        [BINARY, "--gtest_list_tests", "--gtest_filter=ActiveDiskPaxos*"], capture_output=True, text=True, check=True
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
