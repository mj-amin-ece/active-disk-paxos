// A peer's failure is a state. The first RDMA completion that names a killed peer dead marks it unreachable. A
// register batch that still needs it throws `EnvironmentError` (`peer-unreachable`) at once, on both planes. The
// live replicas are untouched.
#include "backends/backend.h"
#include "backends/one_sided.h"
#include "commpass.h"
#include "runtime/registers/core.h"
#include "system/nic/network_interface.h"
#include "two_process.h"
#include "utils/error.h"

#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <thread>
#include <unistd.h>

using namespace commpass;
using namespace std::chrono_literals;

namespace {
const char *test_iface() {
  return std::getenv("COMMPASS_TEST_IFACE");
}

// Two processes on the test interface over RDMA, both holding a one-sided register ("word") and a message-plane
// one ("slot"). The child serves until it is killed.
struct Rig {
  Commpass node_a;
  test_support::Child child;
  net::Position peer;

  static std::optional<Rig> make(std::uint16_t a_port, std::uint16_t b_port) {
    if (geteuid() != 0 || test_iface() == nullptr) {
      return std::nullopt;
    }
    const std::string iface = test_iface();
    if (!system::NetworkInterface(iface).is_rdma_supported()) {
      return std::nullopt;
    }

    const std::string address = system::NetworkInterface(iface).default_ip().to_string();
    const Commpass::RemoteNodesList peers{{"a", address + ":" + std::to_string(a_port)},
                                          {"b", address + ":" + std::to_string(b_port)}};
    auto child = test_support::spawn([&] {
      Commpass node_b =
          Commpass::init(iface, peers, Commpass::Options{.backend = backends::Kind::RDMA, .port = b_port});
      (void) node_b.create_register<std::uint64_t>("word", {.plane = registers::Plane::ONE_SIDED});
      (void) node_b.create_register<std::uint16_t>("slot");
      node_b.run();  // until killed
      return 0;
    });

    Commpass node_a = Commpass::init(iface, peers, Commpass::Options{.backend = backends::Kind::RDMA, .port = a_port});
    Rig rig{.node_a = std::move(node_a), .child = std::move(child), .peer = net::Position{}};
    rig.peer = rig.node_a.cluster().position("b");
    return rig;
  }

  void kill_peer() {
    ::kill(child.pid, SIGKILL);
    (void) test_support::wait_exit(child, 5s);
  }
};
}  // namespace

// The first completion that names a killed peer marks it unreachable. The blocking read that met it throws
// `EnvironmentError` (`peer-unreachable`) within a bound (the RC pair's fail-fast retry).
TEST(KilledPeer, AFlushedOneSidedCompletionMarksThePeerUnreachable) {
  auto rig = Rig::make(13571, 13572);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }
  const auto *plane = rig->node_a.backend().one_sided();
  if (plane == nullptr || !plane->supported()) {
    GTEST_SKIP() << "no one-sided plane on " << test_iface();
  }

  auto word = rig->node_a.create_register<std::uint64_t>("word", {.plane = registers::Plane::ONE_SIDED});
  (void) rig->node_a.create_register<std::uint16_t>("slot");  // created as the child creates it
  EXPECT_TRUE(rig->node_a.cluster().remote(rig->peer).reachable());

  // Alive: a read of b's word works and returns 0. The two inits run side by side, so the read is repeated
  // until the word reads 0, for five seconds at most.
  std::uint64_t seen = ~0ULL;
  const auto probe_done = std::chrono::steady_clock::now() + 5s;
  while ((seen = word.read(1 - word.self())) != 0 && std::chrono::steady_clock::now() < probe_done) {
    std::this_thread::sleep_for(10ms);
  }
  EXPECT_EQ(seen, 0U) << "b's word never read 0 in five seconds (b's init did not finish, or the read is wrong)";

  rig->kill_peer();
  std::optional<ErrorCode> code;
  const auto start = std::chrono::steady_clock::now();
  try {
    (void) word.read(1 - word.self());  // the RC pair retries (fail-fast) and completes with an error
  } catch (const EnvironmentError &error) {
    code = error.code();
  }

  EXPECT_EQ(code, ErrorCode::PEER_UNREACHABLE);
  EXPECT_LT(std::chrono::steady_clock::now() - start, 10s);
  EXPECT_FALSE(rig->node_a.cluster().remote(rig->peer).reachable()) << "the completion did not mark the peer";
  EXPECT_EQ(rig->node_a.backend().stats().unreachable_marks, 1U);
}

// The engine reads the flag. A batch that still needs the dead replica throws `EnvironmentError`
// (`peer-unreachable`) at once on both planes, not at its deadline. `await_async` completes false. The live
// replica (this node) is untouched.
TEST(KilledPeer, ABatchThatNeedsAnUnreachableReplicaFailsAtOnceByCode) {
  auto rig = Rig::make(13573, 13574);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }
  const auto *plane = rig->node_a.backend().one_sided();
  if (plane == nullptr || !plane->supported()) {
    GTEST_SKIP() << "no one-sided plane on " << test_iface();
  }

  auto word = rig->node_a.create_register<std::uint64_t>("word", {.plane = registers::Plane::ONE_SIDED});
  auto slot = rig->node_a.create_register<std::uint16_t>("slot");
  const std::size_t dead = 1 - word.self();
  rig->kill_peer();
  rig->node_a.cluster().remote(rig->peer).set_reachable(
      false);  // what the first completion would do; the application's hook

  // The message plane: no completion ever names a UC peer, but the flag is read before the first send.
  auto message_batch = slot.batch();
  message_batch.read(dead);
  const auto start = std::chrono::steady_clock::now();
  std::optional<ErrorCode> code;
  try {
    (void) message_batch.await(1, 5s);
  } catch (const EnvironmentError &error) {
    code = error.code();
  }
  EXPECT_EQ(code, ErrorCode::PEER_UNREACHABLE);
  EXPECT_LT(std::chrono::steady_clock::now() - start, 500ms)
      << "the batch waited for its deadline instead of failing at once";

  // The asynchronous form.
  auto async_batch = slot.batch();
  async_batch.read(dead);
  std::optional<bool> outcome;
  async_batch.await_async(1, [&](bool succeeded) { outcome = succeeded; }, 5s);
  while (!outcome.has_value()) {
    (void) rig->node_a.step(10ms);
  }
  EXPECT_EQ(outcome, false);

  // The one-sided plane, without a post to make.
  auto one_sided_batch = word.batch();
  one_sided_batch.read(dead);
  code.reset();
  try {
    (void) one_sided_batch.await(1, 5s);
  } catch (const EnvironmentError &error) {
    code = error.code();
  }
  EXPECT_EQ(code, ErrorCode::PEER_UNREACHABLE);

  // The live replica is untouched.
  auto live_batch = slot.batch();
  live_batch.write(slot.self(), 7);
  EXPECT_TRUE(live_batch.await(1, 1s));
}
