"""The A/B table that `ab_table.py` renders from an A/B file."""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parents[1]))
from ab_table import run_ab_table

FIXTURES = Path(__file__).parent / "fixtures"


def test_the_table_gives_medians_deltas_and_failed_runs():
    table = run_ab_table(FIXTURES / "ab-xl170.txt", "xl170", "before", "after")
    assert "| vr_f_1_rdma | throughput_ops |" in table and "delta of the medians" in table
    assert "| cell (xl170) | metric | before: median (min..max) | after: median (min..max) |" in table
    assert "failed runs: new pingpong_auto: 1" in table  # the fixture's one lost round


def test_the_medians_and_the_delta_are_the_fixtures():
    """The numbers, not only the shape.

    The vr_f_1_rdma throughput rows of the fixture give the medians the table prints and their delta."""
    table = run_ab_table(FIXTURES / "ab-xl170.txt", "xl170", "before", "after")
    row = next(line for line in table.splitlines() if line.startswith("| vr_f_1_rdma | throughput_ops |"))
    assert "| 90624.3 (89155.6..91016.5, n=5) | 89793.8 (87698.6..91131.7, n=5) | -0.9 % |" in row, row


def test_the_detectors_latency_is_reported_not_gated(tmp_path: Path):
    """The detection latency folds like the other metrics and its delta is printed, never in bold.

    Detection lands on the ticks of the heartbeat, so a 5 % gate on detect_ms over five rounds would flag the spread
    of the tick itself."""
    f = tmp_path / "ab.txt"
    f.write_text(
        "old rep=1 cell=ukharon_kernel_udp rc=0 detect_ms=310.5\nnew rep=1 cell=ukharon_kernel_udp rc=0 detect_ms=340.0\n"
        "old rep=2 cell=ukharon_kernel_udp rc=0 detect_ms=300.0\nnew rep=2 cell=ukharon_kernel_udp rc=0 detect_ms=330.0\ndone\n"
    )
    table = run_ab_table(f, "t")
    row = next(line for line in table.splitlines() if line.startswith("| ukharon_kernel_udp | detect_ms |"))
    assert "| 305.25 (300..310.5, n=2) | 335 (330..340, n=2) | +9.7 % (reported, not gated) |" in row, row
    assert "**" not in row
