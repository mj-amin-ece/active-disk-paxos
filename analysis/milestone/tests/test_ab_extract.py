"""The record extraction of the A/B script, run with the GNU grep of the system.

The lines of the register cells carry their metrics per role. The pattern must read the YAML-wrapped record line
of the play under GNU grep, whose bracket expressions take `\\n` as two characters. A pattern that relies on
`[^\\n]` folds the p50 of the two roles into one series and loses the throughput under GNU grep, while ugrep reads
it as intended."""

import os
import subprocess
from pathlib import Path

import pytest

AB = Path(__file__).resolve().parents[1] / "ab.sh"
GNU_GREP = "/usr/bin/grep"

# The play's output for a register cell: the two record lines wrapped by Ansible's YAML at eight spaces.
PLAY_OUTPUT = (
    "    - DSM-RESULT role=w node=node1 backend=rdma mode=onesided ops=2000 fast_reads=0 thr_ops_s=83109\n"
    "        p50_us=11.89 p99_us=15.80 p999_us=27.94\n"
    "    - DSM-RESULT role=r node=node2 backend=rdma mode=onesided ops=2000 fast_reads=1657\n"
    "        thr_ops_s=164974 p50_us=5.37 p99_us=9.04 p999_us=17.30\n"
)


def extraction_pipeline(script: Path) -> str:
    """The `nums=$(...)` pipeline of ab.sh, verbatim, with GNU grep in place of whatever `grep` resolves to."""
    line = next(hit for hit in script.read_text().splitlines() if hit.strip().startswith("nums=$("))
    inner = line.strip()[len("nums=$(") : -1]
    return inner.replace("grep -aoE", f"{GNU_GREP} -aoE").replace('< "$log"', "")


def extract(script: Path, text: str) -> str:
    if (
        not os.access(GNU_GREP, os.X_OK)
        or "GNU grep" not in subprocess.run([GNU_GREP, "--version"], capture_output=True, text=True, check=False).stdout
    ):
        pytest.skip("the system's grep is not GNU grep")
    return subprocess.run(
        ["bash", "-c", extraction_pipeline(script)], input=text, capture_output=True, text=True, check=True
    ).stdout


def test_the_register_cells_metrics_are_extracted_per_role_under_gnu_grep() -> None:
    nums = extract(AB, PLAY_OUTPUT)
    assert nums.split() == ["w_thr_ops_s=83109", "w_p50_us=11.89", "r_thr_ops_s=164974", "r_p50_us=5.37"]


def test_the_ping_pong_and_vr_lines_still_extract() -> None:
    assert extract(AB, "    - Avg round-trip: 6.241 us\n").split() == ["rt_us=6.241"]
    assert extract(AB, "    - VR-RESULT throughput_ops=15850.1 p50_us=57.742 p99_us=90.1\n").split() == [
        "throughput_ops=15850.1",
        "p50_us=57.742",
    ]


def test_the_detector_cells_are_gated_with_their_kill() -> None:
    """The detection latency of the kernel twins is among the cells of the A/B.

    The cells run the ring of ukharon on the kernel-side receive over UDP and AF_XDP, a node killed three seconds
    in. The latency comes from the result file of the run."""
    text = AB.read_text()
    for cell in ("ukharon_kernel_udp", "ukharon_kernel_afxdp"):
        line = next(hit for hit in text.splitlines() if hit.strip().startswith(f"[{cell}]="))
        assert (
            "ukharon.yaml" in line
            and '"kill_node": "2"' in line
            and '"kill_after": "3"' in line
            and '"duration": "8"' in line
        )
        assert '"fd_flags": "--topology ring --plane xdp --detect deadline"' in line
    order = next(hit for hit in text.splitlines() if hit.startswith("ORDER=("))
    assert order.rstrip(")").split()[-2:] == ["ukharon_kernel_udp", "ukharon_kernel_afxdp"]
    assert "fd_latency.py" in text, "the detector cells' number comes from the result file"


def test_the_log_directory_is_absolute_so_the_result_file_lands_beside_the_logs() -> None:
    """The log directory is made absolute before the play sees it.

    The play resolves a relative results_file under ansible/, so a relative <outfile> would lose the number of the
    detector cells."""
    line = next(hit for hit in AB.read_text().splitlines() if hit.startswith("LOGDIR="))
    assert "realpath" in line, line
