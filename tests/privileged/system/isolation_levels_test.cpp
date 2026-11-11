#include "system/configuration.h"
#include "system/cpu/placement.h"
#include "system/cpu/topology.h"

#include <fstream>
#include <gtest/gtest.h>
#include <map>
#include <string>
#include <unistd.h>
#include <vector>

using namespace commpass;

// The levels' cgroups. BALANCED moves user.slice off the instance's cores. HIGH_PERFORMANCE moves every sibling
// cgroup of the root: user.slice, system.slice, init.scope, and machine.slice when present. After destruction
// every one is back to what it was before. That may be narrower than the root's set, when a program killed before
// its destructors left the host narrowed.
namespace {
std::string effective(const std::string &cgroup) {
  std::ifstream stream("/sys/fs/cgroup/" + cgroup + "/cpuset.cpus.effective");
  std::string line;
  std::getline(stream, line);
  return line;
}

std::string root_effective() {
  std::ifstream stream("/sys/fs/cgroup/cpuset.cpus.effective");
  std::string line;
  std::getline(stream, line);
  return line;
}
}  // namespace

TEST(IsolationLevels, HighPerformanceMovesEverySiblingCgroup) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "a cgroup needs root";
  }
  const auto topology = system::Topology::read();
  if (topology.cores < 4) {
    GTEST_SKIP() << "four cores at least";
  }

  const std::string all = root_effective();
  std::map<std::string, std::string> before;
  for (const char *sibling : {"user.slice", "system.slice", "init.scope"}) {
    before[sibling] = effective(sibling);  // "" when the cpuset controller is not enabled yet: the root's set in effect
  }

  {
    system::Placement placement(
        system::SystemConfiguration{.isolation_level = system::IsolationLevel::HIGH_PERFORMANCE, .cores = {2}},
        topology);
    placement.apply();
    for (const char *sibling : {"user.slice", "system.slice", "init.scope"}) {
      const std::string cpus = effective(sibling);
      EXPECT_NE(cpus, all) << sibling << " moved off core 2";
      EXPECT_EQ(cpus.find('2'), std::string::npos) << sibling << " is " << cpus;
    }
    EXPECT_EQ(effective("commpass"), "2");
  }

  for (const char *sibling : {"user.slice", "system.slice", "init.scope"}) {
    const std::string expected = before[sibling].empty() ? all : before[sibling];
    EXPECT_EQ(effective(sibling), expected) << sibling << " back to what it was after destruction";
  }
}

TEST(IsolationLevels, BalancedMovesUserSliceOnly) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "a cgroup needs root";
  }
  const auto topology = system::Topology::read();
  if (topology.cores < 3) {
    GTEST_SKIP() << "three cores at least";
  }

  const std::string all = root_effective();
  const std::string user_before = effective("user.slice");
  const std::string system_before = effective("system.slice");

  {
    system::Placement placement(
        system::SystemConfiguration{.isolation_level = system::IsolationLevel::BALANCED, .cores = {2}}, topology);
    placement.apply();
    EXPECT_EQ(effective("user.slice").find('2'), std::string::npos) << "user.slice is " << effective("user.slice");
    EXPECT_EQ(effective("system.slice"), system_before.empty() ? all : system_before)
        << "system.slice untouched under BALANCED";
  }

  EXPECT_EQ(effective("user.slice"), user_before.empty() ? all : user_before)
      << "back to what it was after destruction";
}
