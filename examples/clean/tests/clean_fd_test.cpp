// The two rules of the clean detectors (examples/clean/fd_rules.h): the ring's freeze rule (uFD) and the per-peer
// window rule (FiDe). They are the decisions the four programs make on what they observed. The programs themselves
// are built with the examples; they need at least two nodes, so only their rules are tested here.
#include "fd_rules.h"

#include <cstdint>
#include <gtest/gtest.h>

TEST(CleanFd, ThePredecessorIsFrozenWhenItsCounterDidNotAdvanceSinceTheLastCheck) {
  cfd::Ring ring;
  ring.predecessor_heartbeat = 5;
  EXPECT_FALSE(cfd::predecessor_frozen(ring)) << "the first check snapshots the counter";
  EXPECT_TRUE(cfd::predecessor_frozen(ring)) << "no advance since the snapshot: a suspicion";
  ring.predecessor_heartbeat = 6;
  EXPECT_FALSE(cfd::predecessor_frozen(ring)) << "it advanced: re-armed";
}

TEST(CleanFd, AFullTimeoutPastTheLastHeartbeatIsOneFalsePositiveAndTheWindowAdvances) {
  std::int64_t window_end = 0;
  EXPECT_EQ(cfd::windows_elapsed(1'000, 1'500, 1'000, window_end), 0U) << "half a timeout: nothing";
  EXPECT_EQ(cfd::windows_elapsed(1'000, 2'000, 1'000, window_end), 1U) << "a full timeout: one";
  EXPECT_EQ(window_end, 2'000);
  EXPECT_EQ(cfd::windows_elapsed(1'000, 2'500, 1'000, window_end), 0U) << "the window advanced: half of the next";
  EXPECT_EQ(cfd::windows_elapsed(3'000, 3'200, 1'000, window_end), 0U) << "a fresh heartbeat re-arms from its arrival";
}
