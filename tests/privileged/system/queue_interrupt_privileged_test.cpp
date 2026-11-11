#include "commpass.h"
#include "system/configuration.h"
#include "system/nic/network_interface.h"
#include "system/nic/queue_interrupt.h"
#include "utils/error.h"

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <gtest/gtest.h>
#include <string>
#include <unistd.h>
#include <vector>

using namespace commpass;
using namespace std::chrono_literals;

// The queue's interrupt on a real NIC. While the instance runs, the configured queue's vector follows the rule:
// - the loop's core;
// - the set's last core under HIGH_THROUGHPUT when the set has two or more;
// - left alone when the loop spins on its only core.
// Afterwards it reads its value before. Skips without root, without COMMPASS_TEST_IFACE, on a driver the table
// does not know, or on a NIC whose queue has no vector of its own (virtio's shared one).
namespace {
const char *test_iface() {
  return std::getenv("COMMPASS_TEST_IFACE");
}

std::string affinity_of(unsigned irq) {
  std::ifstream stream("/proc/irq/" + std::to_string(irq) + "/smp_affinity_list");
  std::string line;
  std::getline(stream, line);
  return line;
}
}  // namespace

TEST(QueueInterrupt, TheQueueInterruptFollowsTheRule) {
  if (geteuid() != 0 || test_iface() == nullptr) {
    GTEST_SKIP() << "needs root and COMMPASS_TEST_IFACE";
  }

  const system::NetworkInterface iface(test_iface());
  const auto irq = system::queue_irq("/sys", "/proc", iface.name(), iface.driver(), 0);
  if (!irq.has_value()) {
    GTEST_SKIP() << test_iface() << " (" << iface.driver() << ") has no vector of its own for queue 0";
  }
  const std::string before = affinity_of(*irq);

  // HIGH_THROUGHPUT on two cores: the vector goes to the set's last core.
  {
    auto instance = Commpass::init(test_iface(), {},
                                   Commpass::Options{.system = {.isolation_level = system::IsolationLevel::BALANCED,
                                                                .power_level = async::Policy::HIGH_THROUGHPUT,
                                                                .cores = {1, 2},
                                                                .queues = {0}}});
    (void) instance.timeout(10ms, async::Policy::LOW_POWER, [&] { instance.stop(); });
    instance.run();
    EXPECT_EQ(affinity_of(*irq), "2") << "the set's last under HIGH_THROUGHPUT";
  }
  EXPECT_EQ(affinity_of(*irq), before) << "the value before, after the instance";

  // BALANCED on two cores: the vector goes to the loop's core.
  {
    auto instance = Commpass::init(test_iface(), {},
                                   Commpass::Options{.system = {.isolation_level = system::IsolationLevel::BALANCED,
                                                                .power_level = async::Policy::BALANCED,
                                                                .cores = {1, 2},
                                                                .queues = {0}}});
    (void) instance.timeout(10ms, async::Policy::LOW_POWER, [&] { instance.stop(); });
    instance.run();
    EXPECT_EQ(affinity_of(*irq), "1") << "the loop's core under Balanced";
  }
  EXPECT_EQ(affinity_of(*irq), before);

  // HIGH_THROUGHPUT on one core: the loop spins there and the vector stays where the host has it.
  {
    auto instance = Commpass::init(test_iface(), {},
                                   Commpass::Options{.system = {.isolation_level = system::IsolationLevel::BALANCED,
                                                                .power_level = async::Policy::HIGH_THROUGHPUT,
                                                                .cores = {1},
                                                                .queues = {0}}});
    (void) instance.timeout(10ms, async::Policy::LOW_POWER, [&] { instance.stop(); });
    instance.run();
    EXPECT_EQ(affinity_of(*irq), before)
        << "a loop spinning on its only core keeps the interrupt where the host has it";
  }
  EXPECT_EQ(affinity_of(*irq), before);
}

// `init` throws `ConfigError` (`queues`) for the queue, before any backend is built.
TEST(Configuration, AQueueTheNicLacksIsRefusedByCode) {
  if (geteuid() != 0 || test_iface() == nullptr) {
    GTEST_SKIP() << "needs root and COMMPASS_TEST_IFACE";
  }

  const system::NetworkInterface iface(test_iface());
  if (iface.rx_queue_count() == 0) {
    GTEST_SKIP() << test_iface() << " reports no RX queue count";
  }

  try {
    (void) Commpass::init(test_iface(), {}, Commpass::Options{.system = {.queues = {4095}}});
    FAIL() << "queue 4095";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::QUEUES);
  }
}

// run() twice on one instance moves the queue's interrupt once, and the value before is back after the instance.
TEST(QueueInterrupt, ASecondRunMovesNothingTwice) {
  if (geteuid() != 0 || test_iface() == nullptr) {
    GTEST_SKIP() << "needs root and COMMPASS_TEST_IFACE";
  }

  const system::NetworkInterface iface(test_iface());
  const auto irq = system::queue_irq("/sys", "/proc", iface.name(), iface.driver(), 0);
  if (!irq.has_value()) {
    GTEST_SKIP() << test_iface() << " (" << iface.driver() << ") has no vector of its own for queue 0";
  }
  const std::string before = affinity_of(*irq);

  {
    auto instance = Commpass::init(test_iface(), {},
                                   Commpass::Options{.system = {.isolation_level = system::IsolationLevel::BALANCED,
                                                                .power_level = async::Policy::BALANCED,
                                                                .cores = {1, 2},
                                                                .queues = {0}}});
    (void) instance.timeout(10ms, async::Policy::LOW_POWER, [&] { instance.stop(); });
    instance.run();
    EXPECT_EQ(affinity_of(*irq), "1");
    instance.run();  // returns at once after stop(): nothing is placed twice
    EXPECT_EQ(affinity_of(*irq), "1");
  }
  EXPECT_EQ(affinity_of(*irq), before) << "the value before, after a double run";
}
