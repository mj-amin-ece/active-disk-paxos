#include "system/nic/network_interface.h"
#include "system/system.h"
#include "utils/error.h"

#include <cstdlib>
#include <gtest/gtest.h>
#include <net/if.h>
#include <string>

using namespace commpass;

// The local system describes the one interface it is given and no other. Another interface is described on
// request, once. Describing needs the NIC (COMMPASS_TEST_IFACE), not root.
TEST(LocalSystem, DescribesTheOneInterfaceItIsGivenAndOthersOnRequest) {
  const char *iface = std::getenv("COMMPASS_TEST_IFACE");
  if (iface == nullptr || if_nametoindex(iface) == 0) {
    GTEST_SKIP() << "needs COMMPASS_TEST_IFACE";
  }

  system::LocalSystem local{std::string(iface)};
  EXPECT_EQ(local.interface().name(), iface);
  EXPECT_FALSE(local.interface().xdp_probed()) << "describing an interface does not probe it for XDP";

  const system::NetworkInterface &loopback = local.describe("lo");
  EXPECT_EQ(loopback.name(), "lo");
  EXPECT_EQ(&local.describe("lo"), &loopback) << "described once";
  EXPECT_EQ(&local.describe(iface), &local.interface()) << "the active interface for its own name";

  try {
    (void) local.describe("no-such-interface-0");
    FAIL() << "an unknown name";
  } catch (const EnvironmentError &error) {
    EXPECT_EQ(error.code(), ErrorCode::NO_INTERFACE);
  }

  // The empty name throws `ConfigError` (`invalid-option`): it does not mean the loopback.
  try {
    (void) system::LocalSystem{std::string("")};
    FAIL() << "an empty name";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::INVALID_OPTION);
  }
}

TEST(LocalSystem, DriverOfTheTestInterfaceIsKnownAndTheLoopbackHasNone) {
  const char *iface = std::getenv("COMMPASS_TEST_IFACE");
  if (iface == nullptr || if_nametoindex(iface) == 0) {
    GTEST_SKIP() << "needs COMMPASS_TEST_IFACE";
  }
  EXPECT_FALSE(system::NetworkInterface(std::string(iface)).driver().empty())
      << "the test interface has a driver (virtio_net on the VM)";
  EXPECT_TRUE(system::NetworkInterface("lo").driver().empty())
      << "the loopback has no driver info and that is not an error";
}
