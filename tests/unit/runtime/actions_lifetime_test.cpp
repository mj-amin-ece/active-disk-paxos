#include "commpass.h"
#include "frames.h"
#include "peers.h"
#include "runtime/actions/quorum.h"
#include "runtime/actions/receive.h"
#include "runtime/actions/routine_table.h"
#include "system/cluster.h"
#include "utils/error.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <set>

using namespace commpass;

namespace {

struct TestPayload {
  std::uint32_t value;
};

constexpr std::uint32_t SENTINEL = 0xC0FFEE42;

// Builds a Receive action from temporary condition and update lambdas, the shape of every Commpass::receive<T>()
// call site in examples/. The action must copy the callables into its wrappers: the temporaries die at the end of
// this function. A wrapper holding them by reference would read reused stack memory at any later execute(). A filter
// that compares the payload against a captured value would then read a clobbered value and never match.
__attribute__((noinline)) actions::Receive make_action(std::uint32_t &condition_seen, std::uint32_t &update_seen) {
  std::uint32_t captured = SENTINEL;  // non-const so the by-value capture is mandatory
  return actions::Receive(
      utils::TypeTag<TestPayload>{},
      [captured, &condition_seen](net::Position, const TestPayload &) {
        condition_seen = captured;
        return true;
      },
      [captured, &update_seen](net::Position, TestPayload &payload) { update_seen = captured + payload.value; });
}

// Overwrite the stack region where make_action's temporaries lived, so a
// dangling reference cannot accidentally still read the original values.
__attribute__((noinline)) void scribble_stack() {
  volatile std::uint8_t junk[4096];
  for (auto &byte : junk) {
    byte = 0xAA;
  }
}

// Larger than the short frame fabricated below, so get<BigPayload>() would be
// an out-of-range read if the dispatch did not size-gate.
struct BigPayload {
  std::array<std::uint8_t, 32> blob;
};

}  // namespace

// A frame shorter than the routine's Payload must simply not match. The
// size-slicing backends (AF_XDP slices to desc->len, RDMA to wc.byte_len) hand
// out exactly as many bytes as arrived, and a cluster carries frames from
// several subsystems at once. The gate belongs to the routine table: it runs
// once per frame per tag, before any routine's callable. An ungated
// get<Payload>() would throw std::out_of_range out of the loop.
TEST(ActionsLifetime, ShortFrameDoesNotMatchLargerPayload) {
  RoutineTable table;
  bool condition_ran = false;
  bool update_ran = false;
  table.register_receive<BigPayload>(
      [&condition_ran](net::Position, const BigPayload &) {
        condition_ran = true;
        return true;
      },
      [&update_ran](net::Position, BigPayload &) { update_ran = true; });

  std::array<std::uint8_t, 64> scratch{};
  auto frame = test_support::frame_of<BigPayload>(scratch, 8);
  EXPECT_NO_THROW(table.execute(frame));
  EXPECT_FALSE(condition_ran);
  EXPECT_FALSE(update_ran);
}

// Under the std::true_type{} "always match" shorthand, the documented form
// that examples/receive.cpp uses, a short frame must reach neither the user
// update nor an exception.
TEST(ActionsLifetime, ConstantConditionShortFrameDoesNotRunUpdate) {
  RoutineTable table;
  bool update_ran = false;
  table.register_receive<BigPayload>(std::true_type{},
                                     [&update_ran](net::Position, BigPayload &) { update_ran = true; });

  std::array<std::uint8_t, 64> scratch{};
  auto frame = test_support::frame_of<BigPayload>(scratch, 8);
  EXPECT_NO_THROW(table.execute(frame));
  EXPECT_FALSE(update_ran);
  EXPECT_EQ(table.dropped_short(), 1U);
}

// The constant condition must not match a short frame either: gating only the
// update is not enough. Quorum::execute and Ack::execute both branch on the
// condition. A matching short frame would enter the quorum's tally and make
// the ack echo the unparsed frame back. The table's gate runs before every kind.
TEST(ActionsLifetime, ConstantConditionShortFrameDoesNotMatch) {
  RoutineTable table;
  int echoed = 0;
  // An ack would need a backend to count its sends. A receive whose condition
  // records the match passes the same gate, so the assertion is on the
  // condition.
  bool matched = false;
  table.register_receive<BigPayload>(
      [&matched](net::Position, const BigPayload &) {
        matched = true;
        return true;
      },
      [&echoed](net::Position, BigPayload &) { ++echoed; });

  std::array<std::uint8_t, 64> scratch{};
  auto frame = test_support::frame_of<BigPayload>(scratch, 8);
  table.execute(frame);
  EXPECT_FALSE(matched);
  EXPECT_EQ(echoed, 0);
}

// Two short frames from two senders, then two full frames: the tally must
// count each sender exactly once, and only for the full frames. This mirrors
// the tally of Quorum::execute over the condition the table lets through.
TEST(ActionsLifetime, ShortFramesDoNotEnterAConstantConditionQuorumTally) {
  RoutineTable table;
  std::size_t in_quorum = 0;
  std::size_t fired = 0;
  std::set<std::uint16_t> counted;
  table.register_receive<BigPayload>(std::true_type{}, [&](net::Position from, BigPayload &) {
    if (counted.insert(from.value).second) {
      ++in_quorum;
    }
    if (in_quorum == 2) {
      ++fired;
    }
  });
  const auto offer = [&](net::Position from, std::size_t bytes) {
    std::array<std::uint8_t, 64> scratch{};
    auto frame = test_support::frame_of<BigPayload>(scratch, bytes, from);
    table.execute(frame);
  };

  offer(net::Position{1}, 8);  // short: must be ignored entirely
  offer(net::Position{2}, 8);
  EXPECT_EQ(in_quorum, 0U);
  EXPECT_EQ(fired, 0U);

  offer(net::Position{1}, sizeof(BigPayload));
  offer(net::Position{2}, sizeof(BigPayload));
  EXPECT_EQ(in_quorum, 2U);
  EXPECT_EQ(fired, 1U);
}

// The same routine does fire once the frame is long enough: the gate must not
// silently swallow legitimate traffic.
TEST(ActionsLifetime, ConstantConditionFullFrameRunsUpdate) {
  RoutineTable table;
  bool update_ran = false;
  table.register_receive<BigPayload>(std::true_type{},
                                     [&update_ran](net::Position, BigPayload &) { update_ran = true; });

  std::array<std::uint8_t, 64> scratch{};
  auto frame = test_support::frame_of<BigPayload>(scratch, sizeof(BigPayload));
  table.execute(frame);
  EXPECT_TRUE(update_ran);
  EXPECT_EQ(table.dropped_short(), 0U);
}

// The gate measures the bytes after the headers: a frame long enough overall
// but too short after its eight-byte header is still not this Payload.
TEST(ActionsLifetime, ShortBodyAfterHeadersDoesNotMatch) {
  RoutineTable table;
  bool condition_ran = false;
  table.register_receive<TestPayload>(
      [&condition_ran](net::Position, const TestPayload &) {
        condition_ran = true;
        return true;
      },
      [](net::Position, TestPayload &) {});

  // 10 bytes total, 8 of them the header: only 2 body bytes for a 4-byte payload.
  std::array<std::uint8_t, 16> scratch{};
  auto frame = test_support::frame_of<TestPayload>(scratch, sizeof(TestPayload) - 2);
  EXPECT_NO_THROW(table.execute(frame));
  EXPECT_FALSE(condition_ran);
}

TEST(ActionsLifetime, ReceiveCopiesTemporaryCallables) {
  std::uint32_t condition_seen = 0;
  std::uint32_t update_seen = 0;
  actions::Receive action = make_action(condition_seen, update_seen);
  scribble_stack();

  TestPayload payload{.value = 1};
  mem::OwnedBuffer buffer(sizeof(TestPayload));
  std::memcpy(buffer.data(), &payload, sizeof(payload));
  net::Packet<mem::ViewBuffer> packet(buffer.as_ref(), 0);
  net::Frame<> frame(net::Position{1}, std::move(packet));

  action.execute(frame);

  EXPECT_EQ(condition_seen, SENTINEL);
  EXPECT_EQ(update_seen, SENTINEL + 1);
}

namespace {
/** A payload whose `round` the keyed quorum tests select the tally by. */
struct Vote {
  std::uint32_t value;
  std::uint64_t round;
};

/** Three peers at positions 0, 1, 2, a routine table, and the two ways of offering a frame: a bare BigPayload, or a
 * Vote of a round. */
struct QuorumRig {
  system::Cluster cluster{std::string("lo")};
  RoutineTable table;

  QuorumRig() {
    test_support::assign_positions(
        cluster,
        {{.name = "p0", .ip = "10.1.2.3"}, {.name = "p1", .ip = "10.1.2.4"}, {.name = "p2", .ip = "10.1.2.5"}});
  }

  void offer(net::Position from) {
    std::array<std::uint8_t, 64> scratch{};
    auto frame = test_support::frame_of<BigPayload>(scratch, sizeof(BigPayload), from);
    table.execute(frame);
  }

  void offer_vote(net::Position from, std::uint64_t round) {
    std::array<std::uint8_t, 64> scratch{};
    auto frame = test_support::frame_of<Vote>(scratch, sizeof(Vote), from);
    frame.get<Vote>().round = round;
    table.execute(frame);
  }
};
}  // namespace

// The update runs on the frame of the k-th distinct sender and never again for that round, not even for a repeat
// vote.
TEST(ActionsLifetime, TheQuorumFiresOnceOnTheKthDistinctSender) {
  QuorumRig rig;
  std::size_t fired = 0;
  rig.table.register_quorum<BigPayload>(2, rig.cluster, std::true_type{},
                                        [&](net::Position, BigPayload &) { ++fired; });

  rig.offer(net::Position{0});
  EXPECT_EQ(fired, 0U) << "one sender is below the quorum of two";
  rig.offer(net::Position{1});
  EXPECT_EQ(fired, 1U) << "the second distinct sender completes the quorum";
  rig.offer(net::Position{2});
  EXPECT_EQ(fired, 1U) << "a third sender runs nothing: the round is done";
  rig.offer(net::Position{0});
  EXPECT_EQ(fired, 1U);
}

TEST(ActionsLifetime, ARepeatVoteAfterTheQuorumRunsNothing) {
  QuorumRig rig;
  std::size_t fired = 0;
  rig.table.register_quorum<BigPayload>(2, rig.cluster, std::true_type{},
                                        [&](net::Position, BigPayload &) { ++fired; });

  rig.offer(net::Position{0});
  rig.offer(net::Position{1});
  EXPECT_EQ(fired, 1U);

  for (int repeat = 0; repeat < 3; ++repeat) {
    rig.offer(net::Position{1});
  }
  EXPECT_EQ(fired, 1U) << "a retransmitted vote runs nothing";
}

// The key is read from the payload.
TEST(ActionsLifetime, TheKeyedQuorumKeepsOneTallyPerKey) {
  QuorumRig rig;
  std::vector<std::uint64_t> fired;
  rig.table.register_quorum<Vote>(
      2, rig.cluster, actions::Quorum::Rounds{8}, [](const Vote &vote) { return vote.round; }, std::true_type{},
      [&](net::Position, Vote &vote) { fired.push_back(vote.round); });

  rig.offer_vote(net::Position{0}, 7);
  rig.offer_vote(net::Position{0}, 9);
  rig.offer_vote(net::Position{1}, 9);
  EXPECT_EQ(fired, (std::vector<std::uint64_t>{9})) << "round 9 has two distinct senders, round 7 one";

  rig.offer_vote(net::Position{1}, 7);
  EXPECT_EQ(fired, (std::vector<std::uint64_t>{9, 7}));
}

// The table is direct-mapped (key % rounds); a greater key claims the entry an
// older open round holds, and the eviction is counted.
TEST(ActionsLifetime, AGreaterKeyClaimsTheEntryAndTheEvictionIsCounted) {
  QuorumRig rig;
  std::size_t fired = 0;
  rig.table.register_quorum<Vote>(
      2, rig.cluster, actions::Quorum::Rounds{2}, [](const Vote &vote) { return vote.round; }, std::true_type{},
      [&](net::Position, Vote &) { ++fired; });

  rig.offer_vote(net::Position{0}, 1);  // opens entry 1
  rig.offer_vote(net::Position{0}, 3);  // 3 % 2 == 1: claims the entry; round 1 is evicted before it fired
  EXPECT_EQ(rig.table.quorum_evictions(), 1U);
  EXPECT_EQ(fired, 0U);

  rig.offer_vote(net::Position{1}, 3);
  EXPECT_EQ(fired, 1U) << "round 3's second sender fires it";
  EXPECT_EQ(rig.table.quorum_evictions(), 1U);

  // A displaced round that had fired is not an eviction: nothing was lost.
  rig.offer_vote(net::Position{0}, 5);  // 5 % 2 == 1: claims the entry round 3 holds, which fired
  EXPECT_EQ(rig.table.quorum_evictions(), 1U) << "a done round displaced is not an eviction";
  EXPECT_EQ(fired, 1U);
}

TEST(ActionsLifetime, ALateVoteForASmallerKeyIsDropped) {
  QuorumRig rig;
  std::size_t fired = 0;
  rig.table.register_quorum<Vote>(
      2, rig.cluster, actions::Quorum::Rounds{2}, [](const Vote &vote) { return vote.round; }, std::true_type{},
      [&](net::Position, Vote &) { ++fired; });

  rig.offer_vote(net::Position{0}, 3);
  rig.offer_vote(net::Position{1}, 1);  // 1 % 2 == 1: the entry holds round 3, a greater key, so this vote is late
  EXPECT_EQ(rig.table.quorum_late_votes(), 1U);
  EXPECT_EQ(fired, 0U);

  rig.offer_vote(net::Position{1}, 3);
  EXPECT_EQ(fired, 1U) << "the late vote did not disturb round 3's tally";
}

TEST(ActionsLifetime, AZeroThresholdOrZeroRoundsIsRefusedByCode) {
  QuorumRig rig;

  try {
    rig.table.register_quorum<BigPayload>(0, rig.cluster, std::true_type{}, [](net::Position, BigPayload &) {});
    FAIL() << "a zero threshold was registered";
  } catch (const LogicError &error) {
    EXPECT_EQ(error.code(), ErrorCode::BAD_ARGUMENT);
  }

  try {
    rig.table.register_quorum<Vote>(
        2, rig.cluster, actions::Quorum::Rounds{0}, [](const Vote &vote) { return vote.round; }, std::true_type{},
        [](net::Position, Vote &) {});
    FAIL() << "zero rounds were registered";
  } catch (const LogicError &error) {
    EXPECT_EQ(error.code(), ErrorCode::BAD_ARGUMENT);
  }
}
