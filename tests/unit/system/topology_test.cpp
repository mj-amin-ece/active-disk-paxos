#include "fake_sysfs.h"
#include "system/configuration.h"
#include "system/cpu/isolation.h"
#include "system/cpu/placement.h"
#include "system/cpu/topology.h"
#include "utils/error.h"

#include <gtest/gtest.h>
#include <string>
#include <vector>

using namespace commpass;

// The topology-aware choice of cores, on a made-up host. It has sixteen CPUs over eight physical cores (the sibling of
// i is i + 8), two NUMA nodes, the data NIC on node 1. Node 0 holds the physical cores 0-3 with their siblings 8-11,
// node 1 the cores 4-7 with 12-15.

TEST(Topology, TheReaderSeesTheHostAsSysfsTellsIt) {
  const test_support::FakeSysfs sysfs(16, 2, 2, 1, {}, "fake0");
  const auto topology = system::Topology::read(sysfs.root, "fake0");
  EXPECT_EQ(topology.cores, 16U);
  EXPECT_EQ(topology.siblings[4], (std::vector<unsigned>{4, 12}));
  EXPECT_EQ(topology.numa_node[4], 1);
  EXPECT_EQ(topology.numa_node[0], 0);
  EXPECT_EQ(topology.nic_node, 1);
  EXPECT_TRUE(topology.boot_isolated.empty());
}

TEST(Topology, TheAutomaticChoiceSkipsCoreZeroAndSiblingsAndPrefersTheNicsNode) {
  const test_support::FakeSysfs sysfs(16, 2, 2, 1, {}, "fake0");
  const auto topology = system::Topology::read(sysfs.root, "fake0");

  const auto balanced =
      system::choose_cores(topology, system::IsolationLevel::BALANCED, system::KernelIsolatedCores::IGNORE);
  EXPECT_EQ(balanced.cores, (std::vector<unsigned>{4})) << balanced.reason;  // the NIC's node, not core 0
  EXPECT_TRUE(balanced.excluded_siblings.empty());

  const auto high =
      system::choose_cores(topology, system::IsolationLevel::HIGH_PERFORMANCE, system::KernelIsolatedCores::IGNORE);
  EXPECT_EQ(high.cores, (std::vector<unsigned>{4})) << high.reason;
  EXPECT_EQ(high.excluded_siblings, (std::vector<unsigned>{12}));
}

TEST(Topology, BootIsolatedCoresComeFirstUnderPrefer) {
  const test_support::FakeSysfs sysfs(16, 2, 2, 1, {6, 7}, "fake0");
  const auto topology = system::Topology::read(sysfs.root, "fake0");
  EXPECT_EQ(topology.boot_isolated, (std::vector<unsigned>{6, 7}));
  EXPECT_EQ(system::choose_cores(topology, system::IsolationLevel::BALANCED, system::KernelIsolatedCores::PREFER).cores,
            (std::vector<unsigned>{6}));
  EXPECT_EQ(system::choose_cores(topology, system::IsolationLevel::BALANCED, system::KernelIsolatedCores::IGNORE).cores,
            (std::vector<unsigned>{4}))
      << "the reserved cores left alone";
}

TEST(Topology, RequireWithoutBootIsolatedCoresIsRefusedByCode) {
  const test_support::FakeSysfs sysfs(16, 2, 2, 1, {}, "fake0");
  const auto topology = system::Topology::read(sysfs.root, "fake0");
  try {
    (void) system::choose_cores(topology, system::IsolationLevel::BALANCED, system::KernelIsolatedCores::REQUIRE);
    FAIL() << "REQUIRE on a host without isolcpus";
  } catch (const EnvironmentError &e) {
    EXPECT_EQ(e.code(), ErrorCode::ISOLATION);
  }
}

TEST(Topology, WithoutANicNodeTheFirstNodeIsTaken) {
  // A virtual machine's shape: four cores, one thread each, a NIC without a node.
  const test_support::FakeSysfs sysfs(4, 1, 1, -1, {}, "eth0");
  const auto topology = system::Topology::read(sysfs.root, "eth0");
  EXPECT_EQ(topology.nic_node, -1);

  EXPECT_EQ(system::choose_cores(topology, system::IsolationLevel::BALANCED, system::KernelIsolatedCores::IGNORE).cores,
            (std::vector<unsigned>{1}));
  EXPECT_EQ(
      system::choose_cores(topology, system::IsolationLevel::HIGH_PERFORMANCE, system::KernelIsolatedCores::IGNORE)
          .excluded_siblings,
      (std::vector<unsigned>{}))
      << "no SMT: nothing to exclude";
}

TEST(Topology, AnImpossibleCoreSetIsRefusedByCodeBeforeTheCgroup) {
  const test_support::FakeSysfs sysfs(8, 1, 1, 0, {6}, "fake0");
  const auto topology = system::Topology::read(sysfs.root, "fake0");

  try {
    system::check_cores(topology, std::vector<unsigned>{9}, system::KernelIsolatedCores::IGNORE);
    FAIL() << "core 9 on an eight-core host";
  } catch (const ConfigError &e) {
    EXPECT_EQ(e.code(), ErrorCode::ISOLATION);
    EXPECT_NE(std::string(e.what()).find('9'), std::string::npos) << e.what();
  }

  try {
    system::check_cores(topology, std::vector<unsigned>{6}, system::KernelIsolatedCores::IGNORE);
    FAIL() << "a boot-isolated core under IGNORE";
  } catch (const ConfigError &e) {
    EXPECT_NE(std::string(e.what()).find('6'), std::string::npos) << e.what();
  }

  system::check_cores(topology, std::vector<unsigned>{6}, system::KernelIsolatedCores::PREFER);  // adopted: allowed
  system::check_cores(topology, std::vector<unsigned>{1, 2}, system::KernelIsolatedCores::IGNORE);
}

// HIGH_PERFORMANCE moves every sibling cgroup of the root off the instance's cores, so a host must keep three.
// Too few cores throw `EnvironmentError` (`too-few-cores`) before any cgroup is touched (no root needed), and the
// isolation hold stays free.
TEST(Placement, HighPerformanceNeedsFourCores) {
  const test_support::FakeSysfs sysfs(2, 1, 1, -1, {}, "eth0");
  const auto topology = system::Topology::read(sysfs.root, "eth0");

  try {
    const system::Placement high(
        system::SystemConfiguration{.isolation_level = system::IsolationLevel::HIGH_PERFORMANCE}, topology);
    FAIL() << "HIGH_PERFORMANCE on two cores";
  } catch (const EnvironmentError &e) {
    EXPECT_EQ(e.code(), ErrorCode::TOO_FEW_CORES);
  }
  EXPECT_FALSE(system::Placement::isolation_held()) << "nothing held after the refusal";
}

// Under PREFER and REQUIRE a boot-isolated core on the data NIC's node comes before one on another node. Without
// any there, the first boot-isolated core is taken.
TEST(Topology, PreferTakesABootIsolatedCoreOnTheNicsNodeFirst) {
  const test_support::FakeSysfs sysfs(16, 2, 2, 1, {2, 3, 6, 7}, "fake0");  // node 0: 0-3,8-11; node 1: 4-7,12-15
  const auto topology = system::Topology::read(sysfs.root, "fake0");
  EXPECT_EQ(system::choose_cores(topology, system::IsolationLevel::BALANCED, system::KernelIsolatedCores::PREFER).cores,
            (std::vector<unsigned>{6}));

  const test_support::FakeSysfs other(16, 2, 2, 1, {2, 3}, "fake0");  // none on the NIC's node
  EXPECT_EQ(system::choose_cores(system::Topology::read(other.root, "fake0"), system::IsolationLevel::BALANCED,
                                 system::KernelIsolatedCores::REQUIRE)
                .cores,
            (std::vector<unsigned>{2}));
}

// An offline CPU (a gap in the online list) is neither chosen nor accepted, and a duplicated core is refused.
TEST(Topology, AnOfflineCoreIsNeitherChosenNorAccepted) {
  const test_support::FakeSysfs sysfs(4, 1, 1, -1, {}, "eth0", "0,2-3");  // CPU 1 hot-unplugged
  const auto topology = system::Topology::read(sysfs.root, "eth0");
  EXPECT_EQ(topology.cores, 4U);
  EXPECT_EQ(topology.online, (std::vector<unsigned>{0, 2, 3}));
  EXPECT_EQ(system::choose_cores(topology, system::IsolationLevel::BALANCED, system::KernelIsolatedCores::IGNORE).cores,
            (std::vector<unsigned>{2}));

  try {
    system::check_cores(topology, std::vector<unsigned>{1}, system::KernelIsolatedCores::IGNORE);
    FAIL() << "an offline core";
  } catch (const ConfigError &e) {
    EXPECT_NE(std::string(e.what()).find('1'), std::string::npos) << e.what();
  }

  try {
    system::check_cores(topology, std::vector<unsigned>{2, 2}, system::KernelIsolatedCores::IGNORE);
    FAIL() << "a duplicated core";
  } catch (const ConfigError &e) {
    EXPECT_NE(std::string(e.what()).find("twice"), std::string::npos) << e.what();
  }
}

// A malformed node file is no node, not an untyped exception out of run().
TEST(Topology, AMalformedNodeFileIsNoNode) {
  const test_support::FakeSysfs sysfs(4, 1, 1, 0, {}, "eth0");
  sysfs.nic_node_text("eth0", "junk");
  EXPECT_EQ(system::Topology::read(sysfs.root, "eth0").nic_node, -1);
}
