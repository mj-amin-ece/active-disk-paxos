#include "commpass.h"
#include "privilege.h"
#include "two_process.h"

#include <atomic>
#include <cstdint>
#include <future>
#include <gtest/gtest.h>
#include <thread>
#include <unistd.h>

using namespace commpass;
using namespace std::chrono_literals;

// stop() makes run() return. It sets a flag the loop checks, and an example calls it from its last event. Without
// it no example could exit on its own, and a single-node instance would spin a core forever.
TEST(RunStop, CronStopsASingleNodeRun) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Commpass instance = Commpass::init("lo");
  std::atomic<int> ticks{0};
  instance.cron(10ms, async::Policy::LOW_POWER, [&] {
    if (ticks.fetch_add(1) + 1 == 5) {
      instance.stop();
    }
  });

  const auto done = std::async(std::launch::async, [&] { instance.run(); });
  ASSERT_EQ(done.wait_for(2s), std::future_status::ready) << "run() did not return after stop()";
  EXPECT_GE(ticks.load(), 5);
}

TEST(RunStop, StopBeforeRunReturnsAtOnce) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Commpass instance = Commpass::init("lo");
  instance.stop();  // already stopped: run() must not spin
  const auto done = std::async(std::launch::async, [&] { instance.run(); });
  EXPECT_EQ(done.wait_for(1s), std::future_status::ready);
}

TEST(RunStop, ReceiveCallbackStopsABackendRun) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  const Commpass::RemoteNodesList peers{{"a", "127.0.0.1:13451"}, {"b", "127.0.0.1:13452"}};
  auto init = [&](std::uint16_t port) {
    return Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = port});
  };

  int control[2];
  ASSERT_EQ(pipe(control), 0);
  auto sender = test_support::spawn([&] {
    Commpass node_a = init(13451);
    char command = 0;
    while (read(control[0], &command, 1) == 1 && command != 'q') {
      std::uint64_t value = 42;
      node_a.backend().send(node_a.cluster().position("b"), value);
    }
    return 0;
  });

  Commpass node_b = init(13452);
  std::atomic<bool> got{false};
  node_b.receive<std::uint64_t>([](net::Position, const std::uint64_t &) { return true; },
                                [&](net::Position, std::uint64_t &value) {
                                  got = (value == 42);
                                  node_b.stop();
                                });

  const auto done = std::async(std::launch::async, [&] { node_b.run(); });
  std::this_thread::sleep_for(200ms);  // the loop is inside receive before the first datagram lands
  ASSERT_EQ(write(control[1], "s", 1), 1);
  if (done.wait_for(2s) != std::future_status::ready) {
    ADD_FAILURE() << "run() did not return within 2 s of the message that called stop()";
    ASSERT_EQ(write(control[1], "s", 1), 1);  // a second datagram ends the blocked receive so the test can finish
    done.wait();
  }

  EXPECT_TRUE(got.load());
  ASSERT_EQ(write(control[1], "q", 1), 1);
  EXPECT_EQ(test_support::wait_exit(sender, 10s), 0) << test_support::drain(sender);
  close(control[0]);
  close(control[1]);
}

TEST(RunStop, StopFromAnotherThreadWakesABlockedUdpRun) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  const Commpass::RemoteNodesList peers{{"a", "127.0.0.1:13553"}, {"b", "127.0.0.1:13554"}};
  int control[2];
  ASSERT_EQ(pipe(control), 0);
  auto peer = test_support::spawn([&] {
    const Commpass node_a =
        Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13553});
    char command = 0;
    while (read(control[0], &command, 1) == 1 && command != 'q') {
    }
    return 0;
  });

  Commpass node_b = Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13554});
  const auto done = std::async(std::launch::async, [&] { node_b.run(); });
  // By then the loop is blocked in ::poll over the socket and the wake descriptor. No frame will come.
  std::this_thread::sleep_for(200ms);

  const auto stop_called = std::chrono::steady_clock::now();
  node_b.stop();
  ASSERT_EQ(done.wait_for(1s), std::future_status::ready)
      << "run() did not return within 1 s of a stop() from another thread";
  EXPECT_LT(std::chrono::steady_clock::now() - stop_called, 100ms);

  ASSERT_EQ(write(control[1], "q", 1), 1);
  EXPECT_EQ(test_support::wait_exit(peer, 10s), 0) << test_support::drain(peer);
  close(control[0]);
  close(control[1]);
}

// stop() on a moved-from instance is a no-op, not a dereference of a null m_impl.
TEST(RunStop, StopOnAMovedFromInstanceIsANoOp) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Commpass node_a = Commpass::init("lo");
  Commpass node_b = std::move(node_a);
  EXPECT_NO_THROW(node_a.stop());  // NOLINT(clang-analyzer-cplusplus.Move): the point of the test
  node_b.stop();
}

TEST(RunStop, CronAndTimeoutBindTheirArguments) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Commpass instance = Commpass::init("lo");
  int cron_sum = 0;
  int timeout_sum = 0;
  (void) instance.cron(5ms, async::Policy::LOW_POWER, [&](int left, int right) { cron_sum = left + right; }, 2, 3);
  (void) instance.timeout(
      5ms, async::Policy::LOW_POWER, [&](int left, int right) { timeout_sum = left * right; }, 4, 5);
  (void) instance.timeout(40ms, async::Policy::LOW_POWER, [&] { instance.stop(); });

  instance.run();
  EXPECT_EQ(cron_sum, 5);
  EXPECT_EQ(timeout_sum, 20);
}
