// The netdev-to-port rule of VPI devices: the port follows the netdev, the one whose GID table names the cluster
// interface. The PCI function decides only for an InfiniBand port under an IPoIB interface, whose GIDs name no
// netdev. A pure function over a fabricated port table, so a ConnectX-3 with a port of each kind is testable on any
// host.
#include "system/nic/rdma_port_rule.h"

#include <array>
#include <gtest/gtest.h>

using namespace commpass::system::nic;

TEST(RdmaPortRule, TheEthernetNetdevOfAVpiCardGetsItsRocePort) {
  // A ConnectX-3 over its Ethernet netdev. Port 1 is InfiniBand: no GID names a netdev, and it is on the same PCI
  // function. Port 2 is Ethernet, and its GID names the netdev. A rule that matched the PCI function first would
  // take port 1.
  const std::array facts{
      PortFacts{.port = 1, .active = true, .ethernet = false, .gid_names_netdev = false, .pci_colocated = true},
      PortFacts{.port = 2, .active = true, .ethernet = true, .gid_names_netdev = true, .pci_colocated = true}};

  const auto chosen = choose_rdma_port(facts);
  ASSERT_TRUE(chosen.has_value());
  EXPECT_EQ(chosen->port, 2);
  EXPECT_EQ(chosen->rule, RULE_GID_NAMES_NETDEV);
}

TEST(RdmaPortRule, TheIpoibNetdevGetsTheInfinibandPortByTheFallback) {
  // The same card over its IPoIB netdev. No GID names that netdev, so the InfiniBand port on its PCI function is
  // chosen.
  const std::array facts{
      PortFacts{.port = 1, .active = true, .ethernet = false, .gid_names_netdev = false, .pci_colocated = true},
      PortFacts{.port = 2, .active = true, .ethernet = true, .gid_names_netdev = false, .pci_colocated = true}};

  const auto chosen = choose_rdma_port(facts);
  ASSERT_TRUE(chosen.has_value());
  EXPECT_EQ(chosen->port, 1);
  EXPECT_EQ(chosen->rule, RULE_PCI_FUNCTION);
}

TEST(RdmaPortRule, NoPortWhenNothingNamesOrShares) {
  const std::array facts{
      PortFacts{.port = 1, .active = true, .ethernet = true, .gid_names_netdev = false, .pci_colocated = false}};
  EXPECT_FALSE(choose_rdma_port(facts).has_value());
  EXPECT_FALSE(choose_rdma_port({}).has_value());
}

TEST(RdmaPortRule, AnActivePortThatNamesTheNetdevWinsOverAnInactiveOne) {
  // Two ports naming one netdev (a bond): the active one; with none active, the first that names it.
  const std::array facts{
      PortFacts{.port = 1, .active = false, .ethernet = true, .gid_names_netdev = true, .pci_colocated = true},
      PortFacts{.port = 2, .active = true, .ethernet = true, .gid_names_netdev = true, .pci_colocated = true}};
  EXPECT_EQ(choose_rdma_port(facts)->port, 2);

  const std::array down{
      PortFacts{.port = 1, .active = false, .ethernet = true, .gid_names_netdev = true, .pci_colocated = true}};
  EXPECT_EQ(choose_rdma_port(down)->port, 1);
}

// A software RDMA device (soft-RoCE `rxe*`, soft-iWARP `siw*`) has no hardware multicast group. Its active Ethernet
// port must not read as one the group can be built on.
TEST(RdmaPortRule, ASoftwareDeviceHasNoHardwareGroup) {
  EXPECT_TRUE(is_software_rdma_device("rxe0"));
  EXPECT_TRUE(is_software_rdma_device("siw0"));
  EXPECT_FALSE(is_software_rdma_device("mlx5_0"));
  EXPECT_FALSE(is_software_rdma_device("mlx4_0"));
  EXPECT_FALSE(is_software_rdma_device(""));
}
