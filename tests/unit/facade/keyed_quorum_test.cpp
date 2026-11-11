#include "commpass.h"
#include "privilege.h"
#include "two_process.h"

#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>
#include <string>
#include <unistd.h>
#include <vector>

using namespace commpass;
using namespace std::chrono_literals;

// The facade's keyed quorum over the loopback: three UDP processes, two voters sending the same two rounds. The
// parent's quorum of two fires once per round and counts no late vote.
namespace {
const Commpass::RemoteNodesList PEERS{{"node1", "127.0.0.1:13491"},
                                      {"node2", "127.0.0.1:13492"},
                                      {"node3", "127.0.0.1:13493"}};

struct Vote {
  std::uint64_t round;
};

struct Quit {
  std::uint64_t magic;
};

constexpr std::uint64_t QUIT = 0x5155495421212121ULL;

Commpass node(std::uint16_t port) {
  return Commpass::init("lo", PEERS, Commpass::Options{.backend = backends::Kind::UDP, .port = port});
}

/**
 * A voter sends one vote about every 50 ms until the parent's Quit, or for 30 s at most. It votes for round 1 during
 * the first half second and for round 2 after it.
 */
int voter(std::uint16_t port) {
  Commpass voter_node = node(port);
  const net::Position parent = voter_node.cluster().position("node1");

  bool quit = false;
  voter_node.receive<Quit>([](net::Position, const Quit &message) { return message.magic == QUIT; },
                           [&](net::Position, Quit &) { quit = true; });

  const auto start = std::chrono::steady_clock::now();
  const auto give_up = start + 30s;
  while (!quit && std::chrono::steady_clock::now() < give_up) {
    const auto elapsed = std::chrono::steady_clock::now() - start;
    Vote vote{elapsed < 500ms ? 1U : 2U};
    voter_node.backend().send(parent, vote);
    (void) voter_node.step(50ms);
  }

  return quit ? 0 : 4;
}
}  // namespace

TEST(KeyedQuorum, TheFacadeFiresOncePerRoundOverTheLoopback) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  test_support::Child two = test_support::spawn([] { return voter(13492); });
  test_support::Child three = test_support::spawn([] { return voter(13493); });
  Commpass parent = node(13491);
  std::vector<std::uint64_t> fired;
  parent.quorum<Vote>(
      2, [](const Vote &vote) { return vote.round; }, std::true_type{},
      [&](net::Position, Vote &vote) { fired.push_back(vote.round); }, 8);

  const auto deadline = std::chrono::steady_clock::now() + 20s;
  while (fired.size() < 2 && std::chrono::steady_clock::now() < deadline) {
    (void) parent.step(10ms);
  }

  // The voters still vote for round 2: a late vote must not fire it again.
  const auto settle = std::chrono::steady_clock::now() + 300ms;
  while (std::chrono::steady_clock::now() < settle) {
    (void) parent.step(10ms);
  }
  EXPECT_EQ(fired, (std::vector<std::uint64_t>{1, 2}))
      << "once per round, in the rounds' order (the table's counters are pinned at the table level: ActionsLifetime)";

  Quit quit{QUIT};
  for (int i = 0; i < 5; ++i) {
    parent.backend().send(parent.cluster().position("node2"), quit);
    parent.backend().send(parent.cluster().position("node3"), quit);
    (void) parent.step(100ms);
  }

  EXPECT_EQ(test_support::wait_exit(two, 35s), 0) << test_support::drain(two);
  EXPECT_EQ(test_support::wait_exit(three, 35s), 0) << test_support::drain(three);
}
