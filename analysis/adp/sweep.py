#!/usr/bin/env python3
"""The safety sweep of the report: the randomized test of the Active Disk Paxos core over many more schedules.

It rewrites `RandomizedSchedulesLinearize` in `examples/protocols/tests/active_disk_paxos_test.cpp` in place. The new
body runs `<seeds>` seeds for each of 1, 3 and 5 replicas with 2, 4 and 6 clients, and fails on the first violation.
It prints one `SWEEP` line per cell: the fewest and the mean operations completed per schedule, and the schedules
under 20. Run it in a scratch clone, never in a tree you commit from. Then build and run the test:

    python3 analysis/adp/sweep.py 5000
    cmake --build --preset release --target commpass_protocols_test
    ./build/release/examples/protocols/commpass_protocols_test --gtest_filter='ActiveDiskPaxosProtocol.RandomizedSchedulesLinearize'

The report's output is `report/generated/local-sweep.txt`.
"""

from __future__ import annotations

import sys
from pathlib import Path

TEST = Path("examples/protocols/tests/active_disk_paxos_test.cpp")

BODY = """TEST(ActiveDiskPaxosProtocol, RandomizedSchedulesLinearize) {
  for (const std::size_t replicas : {std::size_t{1}, std::size_t{3}, std::size_t{5}}) {
    for (const std::size_t clients : {std::size_t{2}, std::size_t{4}, std::size_t{6}}) {
      std::size_t low = 1000000;
      std::size_t total = 0;
      std::size_t below20 = 0;
      for (unsigned seed = 0; seed < SEEDSU; ++seed) {
        std::size_t completed = 0;
        const std::string_view violation = run_random_schedule(seed, replicas, clients, completed);
        ASSERT_TRUE(violation.empty()) << "replicas " << replicas << " clients " << clients << " seed " << seed;
        low = std::min(low, completed);
        total += completed;
        below20 += completed < 20 ? 1 : 0;
      }
      std::printf("SWEEP replicas=%zu clients=%zu seeds=%u min=%zu mean=%.1f below20=%zu\\n", replicas, clients,
                  SEEDSU, low, static_cast<double>(total) / SEEDSU, below20);
    }
  }
}

"""


def main() -> int:
    """Rewrite the randomized test into the sweep of `sys.argv[1]` seeds."""
    if len(sys.argv) != 2 or not sys.argv[1].isdigit():
        print("usage: sweep.py <seeds>", file=sys.stderr)
        return 1
    text = TEST.read_text()
    start = text.index("TEST(ActiveDiskPaxosProtocol, RandomizedSchedulesLinearize) {")
    end = text.index("// --- the driver against the real primitives ---")
    text = text[:start] + BODY.replace("SEEDS", sys.argv[1]) + text[end:]
    text = text.replace("#include <cstddef>", "#include <algorithm>\n#include <cstddef>\n#include <cstdio>", 1)
    TEST.write_text(text)
    print(f"rewrote {TEST} into a sweep of {sys.argv[1]} seeds per cell")
    return 0


if __name__ == "__main__":
    sys.exit(main())
