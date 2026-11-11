#include "backends/afxdp/backend.h"
#include "commpass.h"
#include "system/nic/network_interface.h"
#include "system/nic/xdp_support.h"

#include <cstdlib>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <unistd.h>

using namespace commpass;

// The AF_XDP backend's steering rule on a NIC with ntuple filters: installed for this process's port at
// construction, removed at destruction. The NIC's rule count is then what it was.
namespace {
const char *test_iface() {
  return std::getenv("COMMPASS_TEST_IFACE");
}
}  // namespace

TEST(AfxdpSteering, TheRuleIsGoneAfterTheBackend) {
  if (geteuid() != 0 || test_iface() == nullptr) {
    GTEST_SKIP() << "needs root and COMMPASS_TEST_IFACE";
  }

  const system::NetworkInterface iface{std::string(test_iface())};
  const std::optional<unsigned> before = iface.ntuple_rule_count();
  if (!before.has_value()) {
    GTEST_SKIP() << test_iface() << " has no ntuple filters (virtio, mlx4): nothing to steer";
  }
  if (iface.xdp_support() == system::XdpSupport::NONE) {
    GTEST_SKIP() << "no XDP on " << test_iface();
  }

  {
    const Commpass instance =
        Commpass::init(test_iface(), {}, Commpass::Options{.backend = backends::Kind::AFXDP, .port = 13307});
    EXPECT_GE(*iface.ntuple_rule_count(), *before)
        << "the rule for this process's port, installed (in place of one a killed run left at its location)";
  }
  EXPECT_EQ(iface.ntuple_rule_count(), before) << "the rule removed with the backend";
}

// Needs ntuple filters and at least two queues: an mlx5 NIC serves, virtio and mlx4 skip.
TEST(AfxdpSteering, TheSocketBindsToTheConfiguredQueueAndTheRuleSteersToIt) {
  if (geteuid() != 0 || test_iface() == nullptr) {
    GTEST_SKIP() << "needs root and COMMPASS_TEST_IFACE";
  }

  const system::NetworkInterface iface(test_iface());
  if (!iface.ntuple_rule_count().has_value()) {
    GTEST_SKIP() << test_iface() << " has no ntuple filters";
  }
  if (iface.rx_queue_count() < 2) {
    GTEST_SKIP() << test_iface() << " has one RX queue";
  }
  if (iface.xdp_support() == system::XdpSupport::NONE) {
    GTEST_SKIP() << "no XDP on " << test_iface();
  }

  auto instance = Commpass::init(
      test_iface(), {}, Commpass::Options{.backend = backends::Kind::AFXDP, .system = {.queues = {1}}, .port = 13611});
  const auto &backend = dynamic_cast<backends::afxdp::Backend &>(instance.backend());

  EXPECT_EQ(backend.queue_set().queues(), std::vector<unsigned>{1}) << "the socket's queue";
  EXPECT_TRUE(backend.queue_set().steered);
  ASSERT_TRUE(backend.steering_location().has_value()) << "the rule installed";
  EXPECT_EQ(iface.ntuple_rule_action(*backend.steering_location()), std::optional<unsigned>{1})
      << "the rule's action is the queue";
}
