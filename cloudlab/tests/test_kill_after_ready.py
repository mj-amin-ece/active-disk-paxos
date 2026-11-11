"""The killer of the killed-replica cells (`tools/kill_after_ready.py`).

The one launch script of the run role launches it beside the replica. It waits for the ready line of the replica,
sleeps until the write time of that line plus `after` seconds, SIGKILLs the program by name and prints one `KILL-AT`
record. Its clock is the replica's, not ansible's: the start latency of a kill task makes the RDMA kill cells fail."""

import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KILLER = ROOT / "tools" / "kill_after_ready.py"


def run_killer(log: Path, after: float, wait_s: float = 10.0) -> subprocess.Popen[str]:
    return subprocess.Popen(
        [sys.executable, str(KILLER), str(log), "DSM-READY ", str(after), "no-such-process-kill-test", str(wait_s)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )


def fields(line: str) -> dict[str, str]:
    return dict(word.split("=", 1) for word in line.split()[1:])


def test_the_kill_falls_after_seconds_from_the_ready_lines_write_time(tmp_path: Path) -> None:
    log = tmp_path / "abd-0.log"
    log.write_text("")
    killer = run_killer(log, after=0.6)
    time.sleep(0.5)
    written = time.time()
    with log.open("a") as f:
        f.write("DSM-READY node=node4 role=p backend=rdma mode=message\n")
    out, _ = killer.communicate(timeout=10)
    ended = time.time()
    assert killer.returncode == 0
    line = [hit for hit in out.splitlines() if hit.startswith("KILL-AT ")]
    assert len(line) == 1, out
    f = fields(line[0])
    assert abs(float(f["ready"]) - written) < 0.2, "ready is the line's write time"
    assert 0.5 <= ended - written <= 1.5, "the kill at ready + after (0.6 s), not at the script's start"
    assert float(f["late_s"]) < 0.2, "launched with the replica: it saw the line within the poll's step"
    assert float(f["kill"]) >= float(f["ready"]) + 0.6 - 0.05


def test_a_ready_line_never_seen_kills_anyway_after_the_wait_and_says_so(tmp_path: Path) -> None:
    log = tmp_path / "abd-0.log"
    log.write_text("")
    killer = run_killer(log, after=0.1, wait_s=0.5)
    out, _ = killer.communicate(timeout=10)
    assert killer.returncode == 0
    f = fields(next(hit for hit in out.splitlines() if hit.startswith("KILL-AT ")))
    assert f["ready"] == "none" and float(f["late_s"]) >= 0.5
