#!/usr/bin/env python3
"""The detection latency of the detectors in one run: the A/B metric of the kernel twins.

It reads a result file (the `results_file` of the ukharon play). The latency runs from the FD-DEATH-PLANNED of the
victim to the first FD-SUSPECT of the victim that any host prints at or after it. Both are on the real clocks of
the hosts: the nodes of the tiers keep NTP, and the run role records its state. The latency is printed as
`detect_ms=<x>` for the line `ab.sh` writes. Exit 2 with the reason on stderr when the run has no planned death or
no suspicion of the victim after it.

Usage: fd_latency.py <result.json>
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

USAGE = "usage: fd_latency.py <result.json>"


def detection_ms(records: list[dict]) -> tuple[float | None, str]:
    """(the latency in ms, "") or (None, the reason): the first suspicion of the victim at or after its planned death."""
    death = next((r for r in records if r.get("prefix") == "FD-DEATH-PLANNED"), None)
    if death is None:
        return None, "no FD-DEATH-PLANNED in the run (the cell needs a kill_node)"
    victim = death["host"]
    planned = int(death["fields"]["t_real_ns"])
    after = sorted(
        int(r["fields"]["t_real_ns"])
        for r in records
        if r.get("prefix") == "FD-SUSPECT"
        and r["fields"].get("name") == victim
        and int(r["fields"]["t_real_ns"]) >= planned
    )
    if not after:
        return None, f"no FD-SUSPECT of {victim} after its planned death"
    return (after[0] - planned) / 1e6, ""


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print(USAGE, file=sys.stderr)
        return 1
    records = json.loads(Path(argv[1]).read_text()).get("records", [])
    ms, reason = detection_ms(records)
    if ms is None:
        print(f"fd_latency: {reason}", file=sys.stderr)
        return 2
    print(f"detect_ms={ms:.1f}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
