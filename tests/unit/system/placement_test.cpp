// The placement as a member of the instance: with IsolationLevel::NONE it touches nothing and holds nothing.
// Pinning a thread reports a failure instead of silently doing nothing.
#include "runtime/async/thread.h"
#include "system/configuration.h"
#include "system/cpu/isolation.h"
#include "system/cpu/placement.h"
#include "system/cpu/topology.h"
#include "utils/error.h"

#include <gtest/gtest.h>
#include <sched.h>

using namespace commpass;

TEST(Placement, NoneHoldsNothing) {
  system::Placement none(system::SystemConfiguration{.isolation_level = system::IsolationLevel::NONE,
                                                     .kernel_isolated_cores = system::KernelIsolatedCores::IGNORE},
                         system::Topology::read());

  EXPECT_FALSE(none.holds());
  EXPECT_FALSE(system::Placement::isolation_held());
  EXPECT_EQ(none.dedicated_cores(), 0U);
  EXPECT_EQ(none.level(), system::IsolationLevel::NONE);

  none.apply();  // a no-op: the thread stays where the kernel put it
  EXPECT_EQ(none.dedicated_cores(), 0U);
}

TEST(Placement, AssignCoresReportsAnImpossibleSet) {
  cpu_set_t impossible;
  CPU_ZERO(&impossible);
  CPU_SET(CPU_SETSIZE - 1, &impossible);  // no machine this tree runs on has core 1023

  try {
    async::this_thread::assign_cores(impossible);
    FAIL() << "pinning to a core the host does not have";
  } catch (const EnvironmentError &e) {
    EXPECT_EQ(e.code(), ErrorCode::ISOLATION);
  }
}
