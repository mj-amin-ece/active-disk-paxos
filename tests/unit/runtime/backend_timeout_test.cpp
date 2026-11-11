#include "commpass.h"
#include "privilege.h"
#include "two_process.h"

#include <chrono>
#include <gtest/gtest.h>
#include <unistd.h>

using namespace std::chrono_literals;

// A real two-process cluster on the loopback, one port per process. The second node must be a process that runs,
// because the bootstrap round does not accept this process's own looped-back datagram as a peer. The wait belongs to
// the loop: an idle step returns false at its deadline.
TEST(BackendTimeout, StepReturnsFalseAtTheDeadline) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  const commpass::Commpass::RemoteNodesList peers{{"node1", "127.0.0.1:13470"}, {"node2", "127.0.0.1:13471"}};
  // The peer exists for discovery only: it exits right after its init, so
  // nothing ever arrives at this process's data socket.
  test_support::Child peer = test_support::spawn([&] {
    (void) commpass::Commpass::init(
        "lo", peers, commpass::Commpass::Options{.backend = commpass::backends::Kind::UDP, .port = 13471});
    return 0;
  });
  commpass::Commpass instance = commpass::Commpass::init(
      "lo", peers, commpass::Commpass::Options{.backend = commpass::backends::Kind::UDP, .port = 13470});

  // The bounds are relative to the requested timeout: a loaded machine may
  // return late, never early, and not an order of magnitude late.
  constexpr auto requested = 50ms;
  const auto start = std::chrono::steady_clock::now();
  const bool did = instance.step(requested);
  const auto elapsed = std::chrono::steady_clock::now() - start;

  EXPECT_FALSE(did) << "an idle step reports nothing done";
  EXPECT_GE(elapsed, requested) << "returned before the deadline";
  EXPECT_LT(elapsed, 10 * requested) << "a loaded machine may be late, not this late";

  EXPECT_EQ(test_support::wait_exit(peer, 10s), 0) << test_support::drain(peer);
}
