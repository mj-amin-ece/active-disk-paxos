#include "commpass.h"
#include "privilege.h"
#include "two_process.h"

#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <thread>
#include <unistd.h>

using namespace commpass;
using namespace std::chrono_literals;

// The register deadline machinery terminates: a write and a read return inside a bounded wall-clock window whether
// the replica answers or not. A write that reported success is readable back. Two processes on the loopback, one
// port each. The second node must be a process that runs, because the bootstrap round does not take this
// process's own datagram for a peer. Each outcome has its own test: a replica that serves and a replica that stays
// silent.
namespace {
constexpr auto DEADLINE = 200ms;
// Twice the deadline plus slack for a loaded machine.
constexpr auto BOUND = 500ms;
const Commpass::RemoteNodesList PEERS{{"node1", "127.0.0.1:13475"}, {"node2", "127.0.0.1:13476"}};

Commpass node(std::uint16_t port) {
  return Commpass::init("lo", PEERS, Commpass::Options{.backend = backends::Kind::UDP, .port = port});
}

/** What the parent sends when its window is over: the replica's routine for it calls stop(). */
struct Quit {
  std::uint64_t magic;
};

constexpr std::uint64_t QUIT = 0x5155495421212121ULL;

/** The replica that serves: its loop runs until the parent's quit message. */
int serving_replica() {
  Commpass replica = node(13476);
  [[maybe_unused]] const auto reg = replica.create_register<std::uint64_t>("epoch");
  replica.receive<Quit>([](net::Position, const Quit &quit) { return quit.magic == QUIT; },
                        [&replica](net::Position, Quit &) { replica.stop(); });
  replica.run();
  return 0;
}

/** The replica that joins the cluster, creates the register and never serves it. */
int silent_replica() {
  Commpass replica = node(13476);
  [[maybe_unused]] const auto reg = replica.create_register<std::uint64_t>("epoch");
  std::this_thread::sleep_for(2s);
  return 0;
}
}  // namespace

TEST(RegisterDeadline, AServedWriteAndReadCompleteWithinTheBound) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  test_support::Child replica = test_support::spawn(serving_replica);
  Commpass client = node(13475);
  ASSERT_EQ(client.cluster_size(), 2U);
  auto reg = client.create_register<std::uint64_t>("epoch");
  ASSERT_EQ(reg.replicas(), 2U);
  const std::size_t other = 1 - reg.self();
  std::this_thread::sleep_for(300ms);  // the replica's loop is up

  const auto write_start = std::chrono::steady_clock::now();
  const bool wrote = reg.write(other, 7, DEADLINE);
  const auto write_elapsed = std::chrono::steady_clock::now() - write_start;
  EXPECT_TRUE(wrote);
  EXPECT_LT(write_elapsed, BOUND);

  const auto read_start = std::chrono::steady_clock::now();
  const std::optional<std::uint64_t> value = reg.read(other, DEADLINE);
  const auto read_elapsed = std::chrono::steady_clock::now() - read_start;
  EXPECT_LT(read_elapsed, BOUND);
  ASSERT_TRUE(value.has_value());
  EXPECT_EQ(*value, 7U);

  Quit quit{QUIT};
  client.backend().send(client.cluster().position("node2"), quit);
  EXPECT_EQ(test_support::wait_exit(replica, 10s), 0) << test_support::drain(replica);
}

TEST(RegisterDeadline, ASilentReplicaTimesOutWithinTheBound) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  test_support::Child replica = test_support::spawn(silent_replica);
  Commpass client = node(13475);
  ASSERT_EQ(client.cluster_size(), 2U);

  // The deadline's own path: the give-up bound is put beyond the deadline, so the silent replica is still
  // unanswered, not given up, when the deadline expires. A bound inside the deadline makes the batch throw
  // `EnvironmentError` (`peer-unreachable`) first, which is the killed-replica test's path below.
  auto reg = client.create_register<std::uint64_t>("epoch", {.give_up_after = 1000});
  const std::size_t other = 1 - reg.self();

  const auto write_start = std::chrono::steady_clock::now();
  const bool wrote = reg.write(other, 7, DEADLINE);
  const auto write_elapsed = std::chrono::steady_clock::now() - write_start;
  EXPECT_FALSE(wrote);
  EXPECT_GE(write_elapsed, DEADLINE) << "returned before the deadline";
  EXPECT_LT(write_elapsed, BOUND);

  const auto read_start = std::chrono::steady_clock::now();
  const std::optional<std::uint64_t> value = reg.read(other, DEADLINE);
  const auto read_elapsed = std::chrono::steady_clock::now() - read_start;
  EXPECT_FALSE(value.has_value());
  EXPECT_GE(read_elapsed, DEADLINE) << "returned before the deadline";
  EXPECT_LT(read_elapsed, BOUND);

  EXPECT_EQ(test_support::wait_exit(replica, 10s), 0) << test_support::drain(replica);
}

namespace {
/** The killed-replica test's own ports: the earlier tests' children may still hold theirs for a moment. */
const Commpass::RemoteNodesList KILLED_PEERS{{"node1", "127.0.0.1:13477"}, {"node2", "127.0.0.1:13478"}};

/** The replica the test kills after one served write. Its register has the client's retransmit and give-up bound. */
int serving_replica_to_kill() {
  Commpass replica =
      Commpass::init("lo", KILLED_PEERS, Commpass::Options{.backend = backends::Kind::UDP, .port = 13478});
  [[maybe_unused]] const auto reg =
      replica.create_register<std::uint64_t>("epoch", {.retransmit = 2ms, .give_up_after = 50});
  replica.receive<Quit>([](net::Position, const Quit &quit) { return quit.magic == QUIT; },
                        [&replica](net::Position, Quit &) { replica.stop(); });
  replica.run();
  return 0;
}
}  // namespace

// A replica that dies is given up after the bound. A batch that needs it then throws `EnvironmentError`
// (`peer-unreachable`), well before its deadline, and the cluster marks the peer unreachable.
TEST(RegisterDeadline, AKilledReplicaFailsABatchThatNeedsItOnTheMessagePlane) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  test_support::Child replica = test_support::spawn(serving_replica_to_kill);
  Commpass client =
      Commpass::init("lo", KILLED_PEERS, Commpass::Options{.backend = backends::Kind::UDP, .port = 13477});

  // The give-up bound is 100 ms. The test reads the give-up on a killed replica well under the 500 ms it allows. A
  // live replica on a loaded host must not be given up on first. A bound of 10 ms (give_up_after 5) would be too
  // short: a sanitizer build on a busy host stalls for longer, and the served write would throw.
  auto reg = client.create_register<std::uint64_t>("epoch", {.retransmit = 2ms, .give_up_after = 50});
  const std::size_t peer = 1 - reg.self();

  EXPECT_TRUE(reg.write(peer, 7, DEADLINE)) << "alive: served";

  test_support::kill(replica);
  const auto start = std::chrono::steady_clock::now();
  EXPECT_THROW((void) reg.write(peer, 8, 2s), EnvironmentError);  // peer-unreachable
  EXPECT_LT(std::chrono::steady_clock::now() - start, 500ms) << "the give-up, not the deadline";
  EXPECT_FALSE(client.cluster().remote(client.cluster().position("node2")).reachable());
}
