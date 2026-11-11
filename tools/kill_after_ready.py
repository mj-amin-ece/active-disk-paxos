#!/usr/bin/env python3
"""The killer of the killed-replica cells.

The run role's one launch script starts it beside the replica it kills, as a second background command of the kill
host. So its clock is the replica's and not ansible's. A kill task in the play would count its delay from the moment
ansible reached it, which with every node launched first can fall after a fast load. The script waits for a line of
`log` starting with `prefix` (the replica's ready line). It sleeps until that line's write time plus `after` seconds,
SIGKILLs every process named `name`, and prints one record for the result file, in this form.

    KILL-AT ready=<epoch> kill=<epoch> late_s=<s>

`late_s` is how late the kill fell against the ready line's write time plus `after`. It is zero when the sleep was
exact, and a poll's step when the line was seen late. A line never seen within `wait_s` (120 by default) kills anyway,
with `ready=none` and `late_s` the wait. Usage: kill_after_ready.py <log> <prefix> <after_s> <name> [<wait_s>]
"""

from __future__ import annotations

import os
import subprocess
import sys
import time

POLL_S = 0.1


def wait_for_line(log: str, prefix: bytes, wait_s: float) -> float | None:
    """The write time of `log` when a line starting with `prefix` is first seen, or None after `wait_s` without one."""
    deadline = time.time() + wait_s
    while time.time() < deadline:
        try:
            with open(log, "rb") as lines:
                if any(line.startswith(prefix) for line in lines):
                    return os.stat(log).st_mtime
        except OSError:
            pass
        time.sleep(POLL_S)
    return None


def main(argv: list[str]) -> int:
    if len(argv) not in (5, 6):
        print("usage: kill_after_ready.py <log> <prefix> <after_s> <name> [<wait_s>]", file=sys.stderr)
        return 2
    log, prefix, after, name = argv[1], argv[2].encode(), float(argv[3]), argv[4]
    wait_s = float(argv[5]) if len(argv) == 6 else 120.0
    started = time.time()
    ready = wait_for_line(log, prefix, wait_s)
    if ready is not None:
        time.sleep(max(0.0, ready + after - time.time()))
    subprocess.run(["pkill", "-9", "-x", name], check=False)
    killed = time.time()
    late = max(0.0, (time.time() - ready - after) if ready is not None else (killed - started))
    ready_word = f"{ready:.3f}" if ready is not None else "none"
    print(f"KILL-AT ready={ready_word} kill={killed:.3f} late_s={late:.3f}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
