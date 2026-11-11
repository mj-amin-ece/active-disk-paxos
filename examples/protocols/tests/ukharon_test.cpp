// Pure-logic tests for the Ukharon FD core, with no Commpass::init and no XDP. They exercise the freeze rule, the
// ring helpers, the alive-set bookkeeping and the clock probe's sample directly, so a developer can run them without
// root or the cluster.

#include "fd_core.h"

#include <gtest/gtest.h>

using ukharon::make_state;
using ukharon::mark_failed;
using ukharon::predecessor_frozen;
using ukharon::predecessor_of;
using ukharon::successor_of;

TEST(UkharonRing, SuccessorWrapsAround) {
  EXPECT_EQ(successor_of(0, 4), 1u);
  EXPECT_EQ(successor_of(2, 4), 3u);
  EXPECT_EQ(successor_of(3, 4), 0u);  // wrap
}

TEST(UkharonRing, PredecessorWrapsAround) {
  EXPECT_EQ(predecessor_of(1, 4), 0u);
  EXPECT_EQ(predecessor_of(2, 4), 1u);
  EXPECT_EQ(predecessor_of(0, 4), 3u);  // wrap
}

TEST(UkharonRing, SingletonRingPointsAtSelf) {
  // Degenerate but well-defined: a 1-node ring is its own predecessor and successor. `examples/fd.cpp` asks for two
  // peers at least, so the detector never runs on such a ring, but the math must not divide by zero.
  EXPECT_EQ(successor_of(0, 1), 0u);
  EXPECT_EQ(predecessor_of(0, 1), 0u);
}

TEST(UkharonState, FreshStateHasEveryoneAlive) {
  const auto state = make_state(0, 5);
  EXPECT_EQ(state.n, 5u);
  EXPECT_EQ(state.alive.size(), 5u);
  for (const auto flag : state.alive) {
    EXPECT_EQ(flag, 1u);
  }
}

TEST(UkharonFreeze, NoNewHeartbeatRaisesSuspicion) {
  auto state = make_state(1, 4);
  // No HEARTBEAT has arrived since the last check: predecessor_heartbeat stayed 0 and the previous value was 0.
  // Suspicion fires.
  EXPECT_TRUE(predecessor_frozen(state));
}

TEST(UkharonFreeze, NewHeartbeatClearsSuspicion) {
  auto state = make_state(1, 4);
  state.predecessor_heartbeat = 7;  // HEARTBEAT delivered
  EXPECT_FALSE(predecessor_frozen(state));
  // A subsequent check without a new heartbeat then fires.
  EXPECT_TRUE(predecessor_frozen(state));
  // Another heartbeat clears it again.
  state.predecessor_heartbeat = 8;
  EXPECT_FALSE(predecessor_frozen(state));
}

TEST(UkharonFreeze, SnapshotAdvancesOnlyWhenAlive) {
  // The previous value must track the most recently observed counter; a freeze tick does not advance it. Otherwise
  // a one-shot heartbeat after a long pause would mask a second freeze.
  auto state = make_state(1, 4);
  state.predecessor_heartbeat = 3;
  EXPECT_FALSE(predecessor_frozen(state));
  EXPECT_EQ(state.predecessor_heartbeat_previous, 3u);
  // Freeze tick: the previous value stays at 3, suspicion raised.
  EXPECT_TRUE(predecessor_frozen(state));
  EXPECT_EQ(state.predecessor_heartbeat_previous, 3u);
}

TEST(UkharonAlive, MarkFailedClearsTheBit) {
  auto state = make_state(0, 4);
  mark_failed(state, 2);
  EXPECT_EQ(state.alive[2], 0u);
  EXPECT_EQ(state.alive[0], 1u);
  EXPECT_EQ(state.alive[1], 1u);
  EXPECT_EQ(state.alive[3], 1u);
}

TEST(UkharonAlive, MarkFailedIsIdempotent) {
  // FAILURE notifications can be delivered again (broadcast). The bookkeeping must tolerate that.
  auto state = make_state(0, 4);
  mark_failed(state, 2);
  mark_failed(state, 2);
  mark_failed(state, 2);
  EXPECT_EQ(state.alive[2], 0u);
}

TEST(UkharonAlive, MarkFailedOutOfRangeIsNoOp) {
  // Defensive: a malformed FAILURE message must not crash.
  auto state = make_state(0, 4);
  mark_failed(state, 99);
  for (std::size_t index = 0; index < 4; ++index) {
    EXPECT_EQ(state.alive[index], 1u);
  }
}

TEST(UkharonProbe, CristianSampleOffsetAndRtt) {
  // The clock of the peer runs 1 ms ahead of ours, with a symmetric 40 us one-way latency. t0 (ours) = 1000 us. The
  // peer stamps at our t = 1040 us, which is 2040 us on its clock. The reply arrives at our t = 1080 us. So offset =
  // peer - us = +1 ms.
  ukharon::UkharonMessage reply{};
  reply.type = ukharon::MsgType::PROBE_REPLY;
  reply.t0_real = 1'000'000;
  reply.t0_steady = 1'000'000;
  reply.t_peer_real = 2'040'000;

  const auto sample = ukharon::probe_sample(reply, /*arrival_real=*/1'080'000, /*arrival_steady=*/1'080'000);
  EXPECT_EQ(sample.offset_ns, 1'000'000);
  EXPECT_EQ(sample.rtt_ns, 80'000u);
}

TEST(UkharonProbe, CristianSampleNegativeOffset) {
  // The clock of the peer runs 500 us behind ours: it stamps our t = 1040 us as 540 us.
  ukharon::UkharonMessage reply{};
  reply.type = ukharon::MsgType::PROBE_REPLY;
  reply.t0_real = 1'000'000;
  reply.t0_steady = 1'000'000;
  reply.t_peer_real = 540'000;

  const auto sample = ukharon::probe_sample(reply, 1'080'000, 1'080'000);
  EXPECT_EQ(sample.offset_ns, -500'000);
  EXPECT_EQ(sample.rtt_ns, 80'000u);
}
