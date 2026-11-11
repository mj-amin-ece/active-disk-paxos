#include "commpass.h"
#include "meta/condition.h"
#include "meta/expression.h"
#include "meta/payload_tag.h"
#include "meta/update.h"
#include "net/frame.h"
#include "two_process.h"

#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>
#include <string>
#include <thread>
#include <unistd.h>

using namespace commpass;
using namespace std::chrono_literals;

namespace {
struct Vote {
  int value;
};

struct Quit {
  std::uint64_t magic;
};

constexpr std::uint64_t QUIT = 0x5155495421212121ULL;

struct Tally : public commpass::State {
  int fired{};
  Tally() = default;
};

/** The keyed test's vote: a value the condition reads and the round the key names. */
struct KeyedVote {
  int value;
  std::uint64_t round;
};

/** The receiver's instruction to the senders: the round to vote for from now on (0: none yet). */
struct Round {
  std::uint64_t number;
};

struct KeyedTally : public commpass::State {
  int fired{};
  std::uint64_t last_round{};
  KeyedTally() = default;
};
}  // namespace

// quorum_kernel counts distinct sender positions from the frame header, so two processes on one host (one IP, two
// ports) are two voters. The receiver alone attaches the XDP program on lo. The senders register no kernel-side
// routine and run over UDP. A generator whose switch is keyed on the IP would refuse the cluster ("one process
// per host").
TEST(QuorumKernelTwoSenders, TwoProcessesOnOneHostAreTwoVoters) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "attaching XDP needs root";
  }

  const Commpass::RemoteNodesList peers{{"r", "127.0.0.1:13501"}, {"s1", "127.0.0.1:13502"}, {"s2", "127.0.0.1:13503"}};
  // A sender votes every 50 ms until the receiver's Quit arrives, or for 20 s at most. The receiver compiles and
  // attaches its program after init, which takes seconds on a slow host: a fixed burst could be over before it
  // listens.
  const auto sender = [&](std::uint16_t port) {
    return [peers, port] {
      Commpass sender_node =
          Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = port});
      const net::Position receiver = sender_node.cluster().position("r");

      bool quit = false;
      sender_node.receive<Quit>([](net::Position, const Quit &quit_message) { return quit_message.magic == QUIT; },
                                [&](net::Position, Quit &) { quit = true; });

      const auto give_up = std::chrono::steady_clock::now() + 20s;
      while (!quit && std::chrono::steady_clock::now() < give_up) {
        Vote vote{1};
        sender_node.backend().send(receiver, vote);
        (void) sender_node.step(50ms);
      }

      return quit ? 0 : 4;
    };
  };

  auto first_sender = test_support::spawn(sender(13502));
  auto second_sender = test_support::spawn(sender(13503));
  Commpass receiver_node =
      Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13501});
  const auto tally = receiver_node.create_state<Tally>();
  xdp::QuorumHandle quorum = receiver_node.quorum_kernel<Vote>(2, meta::Condition("{} == 1", &Vote::value),
                                                               {U("{} = {} + 1", &Tally::fired, &Tally::fired)});

  // The receiver steps its loop while it waits, as run() would. The votes are counted in the kernel, but the UDP
  // data socket is where a sender still in discovery asks for this node's record (and is answered).
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  while (tally->fired == 0 && std::chrono::steady_clock::now() < deadline) {
    (void) receiver_node.step(10ms);
  }
  EXPECT_EQ(tally->fired, 1) << "two distinct sender positions must reach a quorum of two";

  // The senders keep voting every 50 ms. Half a second later the quorum must still have fired once: a round fires
  // on the frame that brings its tally to the threshold and never again.
  const auto settle = std::chrono::steady_clock::now() + 500ms;
  while (std::chrono::steady_clock::now() < settle) {
    (void) receiver_node.step(10ms);
  }
  EXPECT_EQ(tally->fired, 1) << "the quorum fired once; repeat votes run nothing";
  EXPECT_EQ(static_cast<int>(quorum.tally()), 2) << "the round's tally stands at the threshold";

  // A reset forgets the round, which is how the one-round form starts its next round. The senders' next votes
  // open it afresh and fire it again.
  quorum.reset();
  const auto second = std::chrono::steady_clock::now() + 10s;
  while (tally->fired < 2 && std::chrono::steady_clock::now() < second) {
    (void) receiver_node.step(10ms);
  }
  EXPECT_EQ(tally->fired, 2) << "a reset opens the next round";

  Quit quit{QUIT};
  for (int i = 0; i < 5; ++i) {  // a few copies: the senders stop on the first one they see
    receiver_node.backend().send(receiver_node.cluster().position("s1"), quit);
    receiver_node.backend().send(receiver_node.cluster().position("s2"), quit);
    std::this_thread::sleep_for(100ms);
  }

  EXPECT_EQ(test_support::wait_exit(first_sender, 25s), 0) << test_support::drain(first_sender);
  EXPECT_EQ(test_support::wait_exit(second_sender, 25s), 0) << test_support::drain(second_sender);
}

// The keyed kernel-side form executed under the verifier, not pinned by its text alone. The receiver drives the
// senders round by round. Each round of two distinct senders fires once and its tally reads through the handle by
// key. A greater key sharing the entry (9 % 8 == 1) claims it, and a vote for the smaller key after that runs
// nothing.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): the three rounds run in order in one body
TEST(QuorumKernelTwoSenders, KeyedRoundsFireOnceEachAndAGreaterKeyClaimsTheEntry) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "attaching XDP needs root";
  }

  const Commpass::RemoteNodesList peers{{"r", "127.0.0.1:13504"}, {"s1", "127.0.0.1:13505"}, {"s2", "127.0.0.1:13506"}};
  // A sender votes for the round the receiver last named, every 50 ms, until the receiver's Quit arrives or 30 s
  // pass.
  const auto sender = [&](std::uint16_t port) {
    return [peers, port] {
      Commpass sender_node =
          Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = port});
      const net::Position receiver = sender_node.cluster().position("r");

      bool quit = false;
      std::uint64_t round = 0;
      sender_node.receive<Round>(std::true_type{}, [&](net::Position, Round &named) { round = named.number; });
      sender_node.receive<Quit>([](net::Position, const Quit &quit_message) { return quit_message.magic == QUIT; },
                                [&](net::Position, Quit &) { quit = true; });

      const auto give_up = std::chrono::steady_clock::now() + 30s;
      while (!quit && std::chrono::steady_clock::now() < give_up) {
        if (round != 0) {
          KeyedVote vote{1, round};
          sender_node.backend().send(receiver, vote);
        }
        (void) sender_node.step(50ms);
      }

      return quit ? 0 : 4;
    };
  };

  auto first_sender = test_support::spawn(sender(13505));
  auto second_sender = test_support::spawn(sender(13506));
  Commpass receiver_node =
      Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13504});
  auto tally = receiver_node.create_state<KeyedTally>();
  const xdp::QuorumHandle quorum = receiver_node.quorum_kernel<KeyedVote>(
      2, meta::Expression("{}", &KeyedVote::round), meta::Condition("{} == 1", &KeyedVote::value),
      {U("{} = {} + 1", &KeyedTally::fired, &KeyedTally::fired),
       U("{} = {}", &KeyedTally::last_round, &KeyedVote::round)},
      8);

  const auto name_round = [&](std::uint64_t number) {
    for (int i = 0; i < 3; ++i) {  // a few copies: UDP over lo, the senders take the last one they see
      Round round{number};
      receiver_node.backend().send(receiver_node.cluster().position("s1"), round);
      receiver_node.backend().send(receiver_node.cluster().position("s2"), round);
      (void) receiver_node.step(10ms);
    }
  };

  const auto fired_reaches = [&](int count) {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (tally->fired < count && std::chrono::steady_clock::now() < deadline) {
      name_round(tally->last_round == 0 ? 1 : tally->last_round);  // repeated: a sender still in discovery missed it
      (void) receiver_node.step(10ms);
    }
    return tally->fired;
  };

  const auto settle = [&] {
    const auto until = std::chrono::steady_clock::now() + 500ms;
    while (std::chrono::steady_clock::now() < until) {
      (void) receiver_node.step(10ms);
    }
  };

  // Round 1: two distinct senders fire it once; the handle reads its tally by key.
  name_round(1);
  EXPECT_EQ(fired_reaches(1), 1);
  settle();
  EXPECT_EQ(tally->fired, 1) << "round 1 fired once; the senders' repeat votes run nothing";
  EXPECT_EQ(tally->last_round, 1U);
  EXPECT_EQ(static_cast<int>(quorum.tally(1)), 2);

  // Round 2: its own entry, its own firing; round 1's tally still readable.
  name_round(2);
  const auto deadline2 = std::chrono::steady_clock::now() + 10s;
  while (tally->fired < 2 && std::chrono::steady_clock::now() < deadline2) {
    name_round(2);
    (void) receiver_node.step(10ms);
  }
  settle();
  EXPECT_EQ(tally->fired, 2) << "round 2 fires once";
  EXPECT_EQ(tally->last_round, 2U);
  EXPECT_EQ(static_cast<int>(quorum.tally(2)), 2);
  EXPECT_EQ(static_cast<int>(quorum.tally(1)), 2) << "a done round keeps its tally until displaced";

  // Round 9 shares round 1's entry (9 % 8 == 1) and claims it: round 1 is gone from the table.
  name_round(9);
  const auto deadline9 = std::chrono::steady_clock::now() + 10s;
  while (tally->fired < 3 && std::chrono::steady_clock::now() < deadline9) {
    name_round(9);
    (void) receiver_node.step(10ms);
  }
  settle();
  EXPECT_EQ(tally->fired, 3) << "round 9 fires once";
  EXPECT_EQ(tally->last_round, 9U);
  EXPECT_EQ(static_cast<int>(quorum.tally(9)), 2);
  EXPECT_EQ(static_cast<int>(quorum.tally(1)), 0) << "entry 1 holds round 9 now";

  // Round 1 again: a smaller key than the entry's is a late vote and runs nothing.
  name_round(1);
  settle();
  settle();
  EXPECT_EQ(tally->fired, 3) << "a vote for a key below the entry's runs nothing";
  EXPECT_EQ(static_cast<int>(quorum.tally(1)), 0);
  EXPECT_EQ(static_cast<int>(quorum.tally(9)), 2);

  Quit quit{QUIT};
  for (int i = 0; i < 5; ++i) {
    receiver_node.backend().send(receiver_node.cluster().position("s1"), quit);
    receiver_node.backend().send(receiver_node.cluster().position("s2"), quit);
    std::this_thread::sleep_for(100ms);
  }

  EXPECT_EQ(test_support::wait_exit(first_sender, 35s), 0) << test_support::drain(first_sender);
  EXPECT_EQ(test_support::wait_exit(second_sender, 35s), 0) << test_support::drain(second_sender);
}
