#include "commpass.h"

#include <cstdlib>
#include <gtest/gtest.h>
#include <net/if.h>
#include <unistd.h>

using namespace commpass;

TEST(NicQueues, RxQueueCountIsAtLeastOne) {
  const char *iface_env = std::getenv("COMMPASS_TEST_IFACE");
  if (iface_env == nullptr || if_nametoindex(iface_env) == 0 || geteuid() != 0) {
    GTEST_SKIP() << "needs root and COMMPASS_TEST_IFACE";
  }

  Commpass instance = Commpass::init(std::string(iface_env));
  const unsigned queues = instance.local_system().interface().rx_queue_count();
  EXPECT_GE(queues, 1U);
  // The count is the one `ethtool -l` shows (the combined channels, else the RX ones); the two are not compared here.
}

// The AF_XDP payload limit follows the interface MTU, read here.
TEST(NicQueues, MtuOfTheTestInterfaceIsPlausible) {
  const char *iface_env = std::getenv("COMMPASS_TEST_IFACE");
  if (iface_env == nullptr || if_nametoindex(iface_env) == 0 || geteuid() != 0) {
    GTEST_SKIP() << "needs root and COMMPASS_TEST_IFACE";
  }

  Commpass instance = Commpass::init(std::string(iface_env));
  EXPECT_GE(instance.local_system().interface().mtu(), 1280U);  // IPv6's minimum; Ethernet is 1500, jumbo more
  EXPECT_GE(system::NetworkInterface("lo").mtu(), 16384U);      // the loopback's MTU is 65536 on Linux
}
