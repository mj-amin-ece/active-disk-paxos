// The RDMA backend on a cluster without peers: no multicast group is built for nobody. The facade never constructs
// a backend for a single node, so the backend is built directly here.
#include "backends/backend.h"
#include "backends/rdma/backend.h"
#include "peers.h"
#include "system/cluster.h"
#include "system/nic/network_interface.h"

#include <cstdlib>
#include <gtest/gtest.h>
#include <net/if.h>
#include <string>
#include <unistd.h>

using namespace commpass;

TEST(RdmaNoPeers, NoMulticastGroupWithoutPeers) {
  const char *iface = std::getenv("COMMPASS_TEST_IFACE");
  if (geteuid() != 0 || iface == nullptr || if_nametoindex(iface) == 0) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }
  if (!system::NetworkInterface(std::string(iface)).is_rdma_supported()) {
    GTEST_SKIP() << "no RDMA device on " << iface;
  }

  system::Cluster cluster{std::string(iface)};
  test_support::assign_positions(cluster, {});  // self alone
  const backends::rdma::Backend backend(cluster, cluster.local().interface(), backends::RdmaMulticast::AUTO);
  EXPECT_TRUE(backend.multicast_status().starts_with("no peers")) << backend.multicast_status();
}
