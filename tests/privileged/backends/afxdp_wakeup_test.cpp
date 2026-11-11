#include "afxdp_access.h"
#include "backends/afxdp/backend.h"
#include "commpass.h"
#include "shell.h"
#include "two_process.h"
#include "veth_handshake.h"

#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>
#include <string>
#include <unistd.h>

using namespace commpass;
using namespace std::chrono_literals;
using test_support::shell;
using test_support::VethPair;

// The fill ring's wake-up. With XDP_USE_NEED_WAKEUP the kernel sets a flag on the fill ring when it stopped
// receiving for want of frames. After a refill the socket must ask the ring and kick the kernel (a recvfrom), and
// an empty poll must refill a drained ring too. A burst dropped, then silence, must not leave the socket deaf.
namespace {
/** The far end: an instance in its own namespace that serves until the parent's byte. */
int far_end(const test_support::Pipe &unshared, const test_support::Pipe &ready, const test_support::Pipe &done,
            const Commpass::RemoteNodesList &peers) {
  if (const int failed = test_support::take_far_end(unshared, ready); failed != 0) {
    return failed;
  }

  Commpass node_b = Commpass::init(
      "cpv1", peers, Commpass::Options{.backend = backends::Kind::AFXDP, .port = constants::DEFAULT_PORT});

  char byte = 0;
  while (read(done.read_end, &byte, 1) != 1) {
    (void) node_b.step(10ms);
  }
  return 0;
}

struct Rig {
  VethPair veth;
  const Commpass::RemoteNodesList peers{{"a", "10.77.0.1"}, {"b", "10.77.0.2"}};
  test_support::Pipe unshared, ready, done;
  test_support::Child child{test_support::spawn([&] { return far_end(unshared, ready, done, peers); })};

  Rig() {
    char byte = 0;
    if (read(unshared.read_end, &byte, 1) != 1) {
      return;
    }

    (void) shell("ip link set cpv1 netns " + std::to_string(child.pid));
    (void) shell("ip addr add 10.77.0.1/24 dev cpv0 && ip link set cpv0 up");
    const ssize_t told = write(ready.write_end, "g", 1);  // the release build refuses an unread result
    static_cast<void>(told);
  }

  ~Rig() {
    const ssize_t told = write(done.write_end, "d", 1);
    static_cast<void>(told);
    (void) test_support::wait_exit(child, 10s);
  }
};
}  // namespace

TEST(AfxdpWakeup, AnEmptyPollRefillsAndWakesWhenTheFillRingAsks) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "needs root (a veth pair, an AF_XDP socket)";
  }
  const Rig rig;
  if (!rig.veth.created) {
    GTEST_SKIP() << "cannot create a veth pair here";
  }

  Commpass node_a = Commpass::init(
      "cpv0", rig.peers, Commpass::Options{.backend = backends::Kind::AFXDP, .port = constants::DEFAULT_PORT});
  auto &afxdp = dynamic_cast<backends::afxdp::Backend &>(node_a.backend());

  const std::uint64_t before = node_a.backend().stats().rx_wakeups;
  test_support::AfxdpAccess::raise_fill_wakeup_flag(afxdp);
  (void) node_a.step(1ms);  // nothing arrives: an empty poll, then the block's preparation
  // At least one: the empty poll and the block's preparation each read the flag within one iteration. A flag raised
  // by hand is cleared by nobody: a zero-copy kernel clears it when it takes the kick, a copy-mode one never raises
  // it. So one step may kick twice.
  EXPECT_GE(node_a.backend().stats().rx_wakeups, before + 1) << "the ring asked for a wake-up and the step sent one";
}

TEST(AfxdpWakeup, NoWakeUpWhenTheRingDoesNotAsk) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "needs root (a veth pair, an AF_XDP socket)";
  }
  const Rig rig;
  if (!rig.veth.created) {
    GTEST_SKIP() << "cannot create a veth pair here";
  }

  Commpass node_a = Commpass::init(
      "cpv0", rig.peers, Commpass::Options{.backend = backends::Kind::AFXDP, .port = constants::DEFAULT_PORT});

  for (int i = 0; i < 10; ++i) {
    (void) node_a.step(1ms);
  }
  EXPECT_EQ(node_a.backend().stats().rx_wakeups, 0U) << "no flag, no syscall";
}

// A copy-mode socket's sendto hands the kernel one batch of the ring and says EAGAIN for the rest. A batch taken
// is not a refusal. The rest is handed over at the limiter's pace by the loop's polls, not by rounds inside one
// kick. Completions land during a call whenever the device drains at all, so rounds on them would be a syscall
// storm under a busy queue.
TEST(AfxdpWakeup, AHeldRingIsHandedOverABatchPerKickAndDrainedByTheLoop) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "needs root (a veth pair, an AF_XDP socket)";
  }
  const Rig rig;
  if (!rig.veth.created) {
    GTEST_SKIP() << "cannot create a veth pair here";
  }

  Commpass node_a = Commpass::init(
      "cpv0", rig.peers, Commpass::Options{.backend = backends::Kind::AFXDP, .port = constants::DEFAULT_PORT});
  auto &afxdp = dynamic_cast<backends::afxdp::Backend &>(node_a.backend());
  static constexpr std::uint32_t FRAMES = 100;  // three batches of the kernel's 32 and a remainder
  static constexpr std::uint32_t KERNEL_BATCH = 32;

  const std::uint64_t refused_before = node_a.backend().stats().tx_wakeups_refused;
  const std::uint32_t completed_before = test_support::AfxdpAccess::frames_completed(afxdp);
  test_support::AfxdpAccess::hold_tx_kick(afxdp);
  for (std::uint32_t i = 0; i < FRAMES; ++i) {
    std::uint64_t value = i;
    ASSERT_TRUE(node_a.backend().send(node_a.cluster().position("b"), value))
        << "frame " << i << " refused: the ring is 2048 deep";
  }
  ASSERT_EQ(test_support::AfxdpAccess::tx_frames_waiting(afxdp), FRAMES)
      << "the kick held off: every frame waits in the ring";

  test_support::AfxdpAccess::set_tx_kick_retry_in(afxdp, std::chrono::nanoseconds(0));
  (void) node_a.backend().arm_readiness();  // the retry: one kick, one batch
  EXPECT_LE(test_support::AfxdpAccess::frames_completed(afxdp) - completed_before, KERNEL_BATCH)
      << "one kick is one sendto: at most the kernel's batch";
  EXPECT_TRUE(test_support::AfxdpAccess::tx_kick_pending(afxdp))
      << "the rest waits for the limiter, not for rounds inside the kick";

  const auto until = std::chrono::steady_clock::now() + 2s;
  while (test_support::AfxdpAccess::tx_frames_waiting(afxdp) != 0 && std::chrono::steady_clock::now() < until) {
    (void) node_a.step(1ms);
  }
  EXPECT_EQ(test_support::AfxdpAccess::tx_frames_waiting(afxdp), 0U) << "the loop's polls handed the rest over";
  EXPECT_EQ(test_support::AfxdpAccess::frames_completed(afxdp) - completed_before, FRAMES);
  EXPECT_EQ(node_a.backend().stats().tx_wakeups_refused, refused_before) << "a batch taken is progress, not a refusal";
}

// On a zero-copy NIC the kernel clears the fill ring's flag in its NAPI. A spinning loop's empty polls would each
// send a wake-up until it ran. So the wake-up is sent at most once per limiter window, like the TX kick's retry.
TEST(AfxdpWakeup, TwoEmptyPollsWithinTheLimiterSendOneWakeUp) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "needs root (a veth pair, an AF_XDP socket)";
  }
  const Rig rig;
  if (!rig.veth.created) {
    GTEST_SKIP() << "cannot create a veth pair here";
  }

  Commpass node_a = Commpass::init(
      "cpv0", rig.peers, Commpass::Options{.backend = backends::Kind::AFXDP, .port = constants::DEFAULT_PORT});
  auto &afxdp = dynamic_cast<backends::afxdp::Backend &>(node_a.backend());

  struct Nothing : backends::FrameSink {
    void operator()(net::Frame<> & /*frame*/) override {}
  } sink;

  test_support::AfxdpAccess::raise_fill_wakeup_flag(afxdp);
  (void) afxdp.poll(8, sink);
  (void) afxdp.poll(8, sink);  // microseconds later: within the limiter
  EXPECT_EQ(node_a.backend().stats().rx_wakeups, 1U) << "one wake-up for two empty polls within the limiter";
}
