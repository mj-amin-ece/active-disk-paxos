#include "runtime/async/thread.h"
#include "system/configuration.h"
#include "system/cpu/placement.h"
#include "system/cpu/topology.h"
#include "utils/error.h"

#include <gtest/gtest.h>
#include <unistd.h>
#include <vector>

using namespace commpass;

// The explicit core set: applied to the commpass cgroup and the loop's thread, the thread's affinity restored at
// destruction.
TEST(Placement, AnExplicitCoreSetIsAppliedAndRestored) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "a cgroup needs root";
  }
  const auto topology = system::Topology::read();
  if (topology.cores < 3) {
    GTEST_SKIP() << "three cores at least";
  }

  const std::vector<std::size_t> before = async::this_thread::get_cores();
  {
    system::Placement placement(
        system::SystemConfiguration{.isolation_level = system::IsolationLevel::BALANCED, .cores = {1, 2}}, topology);
    EXPECT_EQ(placement.dedicated_cores(), 0U) << "nothing applied before apply()";
    placement.apply();
    EXPECT_EQ(placement.dedicated_cores(), 2U);
    EXPECT_EQ(placement.dedicated_core(), 1U) << "the loop's core is the set's first";
    EXPECT_EQ(async::this_thread::get_cores(), (std::vector<std::size_t>{1}));
    ASSERT_TRUE(placement.cpu().has_value());
    EXPECT_EQ(placement.cpu()->commpass_cgroup().effective_cpus(), "1-2") << "the cgroup's cpuset is the set";
  }
  EXPECT_EQ(async::this_thread::get_cores(), before) << "the affinity in force before is restored";
}
