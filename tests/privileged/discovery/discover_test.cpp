#include "backends/registry.h"
#include "commpass.h"

#include <cstdlib>
#include <gtest/gtest.h>
#include <net/if.h>
#include <unistd.h>

using namespace commpass;

// The interface comes from the environment (COMMPASS_TEST_IFACE, exported by the unit-tests play and by
// `just vm-test`), never from a constant. A test that hard-codes a testbed's NIC name and its XDP mode tests the
// testbed, not the library. What is asserted here holds on any NIC: the probed XDP mode decides AF_XDP
// support, the RDMA device decides RDMA support, and discovering twice gives the same results.
TEST(Discover, SupportFollowsTheProbes) {
  const char *iface_env = std::getenv("COMMPASS_TEST_IFACE");
  if (iface_env == nullptr || if_nametoindex(iface_env) == 0) {
    GTEST_SKIP() << "set COMMPASS_TEST_IFACE to an interface of this host";
  }
  if (geteuid() != 0) {
    GTEST_SKIP() << "probing XDP support needs root";
  }

  const std::string ifname = iface_env;
  Commpass commpass = Commpass::init(std::forward<const std::string>(ifname));
  const system::LocalSystem &local_system = commpass.local_system();
  const auto &interface = local_system.interface();

  // A single node probes nothing at init. The first decision that needs the interface's XDP support probes it.
  EXPECT_FALSE(interface.xdp_probed()) << "a single node without kernel-side routines does not probe at init";
  EXPECT_TRUE(commpass.is_kernel_action_supported()) << "root over UDP on a NIC that takes XDP";
  EXPECT_TRUE(interface.xdp_probed());
  EXPECT_NE(interface.xdp_support(), system::XdpSupport::NONE)
      << "a NIC that supports no XDP mode at all cannot be the test interface";
  EXPECT_EQ(local_system.is_xdp_supported(), interface.xdp_support() != system::XdpSupport::NONE);
  EXPECT_EQ(backends::Registry::builtin().supported(backends::Kind::AFXDP, local_system),
            interface.xdp_support() >= system::XdpSupport::SKB);
  EXPECT_EQ(backends::Registry::builtin().supported(backends::Kind::RDMA, local_system), interface.is_rdma_supported());
  EXPECT_TRUE(backends::Registry::builtin().supported(backends::Kind::UDP, local_system));

  // Discovering again on the same host must give the same results. The probe's result is cached per interface per
  // process, so the second instance reads it.
  Commpass again = Commpass::init(std::forward<const std::string>(ifname));
  EXPECT_TRUE(again.is_kernel_action_supported());
  EXPECT_EQ(again.local_system().interface().xdp_support(), interface.xdp_support());
  EXPECT_EQ(backends::Registry::builtin().supported(backends::Kind::RDMA, again.local_system()),
            backends::Registry::builtin().supported(backends::Kind::RDMA, local_system));
}
