// One isolation holder per process: one cgroup per process is the kernel's model, not the library's. A second
// Placement asking for isolation throws `ConfigError` (`isolation-in-use`) while the first lives, a NONE placement
// coexists, and the destructor releases the hold.
#include "commpass.h"
#include "runtime/async/thread.h"
#include "system/configuration.h"
#include "system/cpu/isolation.h"
#include "system/cpu/placement.h"
#include "system/cpu/topology.h"
#include "utils/error.h"

#include <chrono>
#include <gtest/gtest.h>
#include <unistd.h>

using namespace commpass;

TEST(Placement, ASecondHolderIsRefusedByCodeAndReleasedByDestruction) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "a cgroup needs root";
  }

  {
    const system::Placement first(
        system::SystemConfiguration{.isolation_level = system::IsolationLevel::BALANCED,
                                    .kernel_isolated_cores = system::KernelIsolatedCores::IGNORE},
        system::Topology::read());
    EXPECT_TRUE(first.holds());
    EXPECT_TRUE(system::Placement::isolation_held());

    try {
      const system::Placement second(
          system::SystemConfiguration{.isolation_level = system::IsolationLevel::BALANCED,
                                      .kernel_isolated_cores = system::KernelIsolatedCores::IGNORE},
          system::Topology::read());
      FAIL() << "two holders";
    } catch (const ConfigError &error) {
      EXPECT_EQ(error.code(), ErrorCode::ISOLATION_IN_USE);
    }

    const system::Placement none(
        system::SystemConfiguration{.isolation_level = system::IsolationLevel::NONE,
                                    .kernel_isolated_cores = system::KernelIsolatedCores::IGNORE},
        system::Topology::read());  // allowed beside a holder
    EXPECT_FALSE(none.holds());
    EXPECT_TRUE(system::Placement::isolation_held()) << "the first still holds";
  }

  EXPECT_FALSE(system::Placement::isolation_held()) << "the destructor released the hold";
  const system::Placement third(
      system::SystemConfiguration{.isolation_level = system::IsolationLevel::HIGH_PERFORMANCE,
                                  .kernel_isolated_cores = system::KernelIsolatedCores::IGNORE},
      system::Topology::read());
  EXPECT_TRUE(third.holds());
}

// The hold is taken in run()'s prologue. The second instance inits, and its run() is what throws `ConfigError`
// (`isolation-in-use`).
TEST(Placement, TwoInstancesTheSecondAskingForIsolationIsRefusedByCode) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "a cgroup needs root";
  }

  auto first_instance =
      Commpass::init("lo", {}, Commpass::Options{.system = {.isolation_level = system::IsolationLevel::BALANCED}});
  (void) first_instance.timeout(std::chrono::milliseconds(1), async::Policy::LOW_POWER, [&] { first_instance.stop(); });
  first_instance.run();  // the first instance holds from here

  auto second_instance = Commpass::init(
      "lo", {}, Commpass::Options{.system = {.isolation_level = system::IsolationLevel::BALANCED}, .port = 13602});
  (void) second_instance.timeout(std::chrono::milliseconds(1), async::Policy::LOW_POWER,
                                 [&] { second_instance.stop(); });
  try {
    second_instance.run();
    FAIL() << "a second isolated instance ran";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::ISOLATION_IN_USE);
  }

  const auto plain = Commpass::init("lo", {}, Commpass::Options{.port = 13603});  // NONE beside the holder
  EXPECT_EQ(plain.cluster_size(), 1U);
}

TEST(Placement, ApplyPinsTheCallingThreadToTheDedicatedCore) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "a cgroup needs root";
  }

  system::Placement placement(system::SystemConfiguration{.isolation_level = system::IsolationLevel::BALANCED,
                                                          .kernel_isolated_cores = system::KernelIsolatedCores::IGNORE},
                              system::Topology::read());
  EXPECT_EQ(placement.dedicated_cores(), 0U) << "nothing isolated before apply()";

  placement.apply();
  EXPECT_EQ(placement.dedicated_cores(), 1U) << "the loop's core";
  const std::vector<std::size_t> cores = async::this_thread::get_cores();
  ASSERT_EQ(cores.size(), 1U) << "the calling thread is pinned to one core";
  EXPECT_EQ(cores.front(), placement.dedicated_core());
}
