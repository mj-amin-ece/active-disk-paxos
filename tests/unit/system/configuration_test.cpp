#include "commpass.h"
#include "system/configuration.h"
#include "system/cpu/placement.h"
#include "utils/error.h"

#include <chrono>
#include <gtest/gtest.h>
#include <string>

using namespace commpass;
using namespace std::chrono_literals;

// The paper's config_options as one struct. `Options::system` holds it at init, and `Commpass::config_options()`
// sets it again before `run()`. After `run()` the call throws `LogicError` (`config-after-run`). `queues` is fixed
// at init.

TEST(Configuration, OptionsSystemIsTheConfigurationInForceUntilConfigOptions) {
  Commpass instance = Commpass::init("lo", {}, Commpass::Options{.system = {.power_level = async::Policy::BALANCED}});
  EXPECT_EQ(instance.system_configuration().power_level, async::Policy::BALANCED);
  EXPECT_EQ(instance.system_configuration().isolation_level, system::IsolationLevel::NONE);
  instance.config_options(system::SystemConfiguration{.power_level = async::Policy::LOW_POWER});
  EXPECT_EQ(instance.system_configuration().power_level, async::Policy::LOW_POWER);
}

// After run() the configuration was applied. A later call throws and changes nothing.
TEST(Configuration, ConfigOptionsAfterRunIsRefusedByCode) {
  Commpass instance = Commpass::init("lo", {}, Commpass::Options{.system = {.power_level = async::Policy::BALANCED}});
  (void) instance.timeout(1ms, async::Policy::LOW_POWER, [&] { instance.stop(); });
  instance.run();

  try {
    instance.config_options(system::SystemConfiguration{.power_level = async::Policy::LOW_POWER});
    FAIL() << "config_options after run()";
  } catch (const LogicError &e) {
    EXPECT_EQ(e.code(), ErrorCode::CONFIG_AFTER_RUN);
  }
  EXPECT_EQ(instance.system_configuration().power_level, async::Policy::BALANCED) << "untouched";
}

// The facade counts no entries: a list of several queues is the request the AF_XDP backend resolves into its set.
// Each queue is checked against the NIC at init (the loopback has one), and a queue it lacks throws `ConfigError`
// (`queues`).
TEST(Configuration, SeveralQueuesAreCheckedAgainstTheNicNotCounted) {
  try {
    (void) Commpass::init("lo", {}, Commpass::Options{.system = {.queues = {0, 1}}});
    FAIL() << "queue 1 on the loopback";
  } catch (const ConfigError &e) {
    EXPECT_EQ(e.code(), ErrorCode::QUEUES);
    const std::string what = e.what();
    EXPECT_NE(what.find("queue 1 is not on lo"), std::string::npos) << what;
    EXPECT_EQ(what.find("multi-queue"), std::string::npos) << "the entry count is no refusal: " << what;
  }

  // Every entry is on the NIC, so the list is accepted: the set is the backend's.
  Commpass instance = Commpass::init("lo", {}, Commpass::Options{.system = {.queues = {0, 0}}});
  EXPECT_EQ(instance.system_configuration().queues, (std::vector<unsigned>{0, 0}));
  instance.config_options(system::SystemConfiguration{.queues = {0, 0}});  // the request init had: taken
}

TEST(Configuration, QueuesAfterInitAreRefusedByCode) {
  Commpass instance = Commpass::init("lo", {}, Commpass::Options{.system = {.queues = {0}}});
  try {
    instance.config_options(system::SystemConfiguration{.queues = {}});
    FAIL() << "queues changed after init";
  } catch (const ConfigError &e) {
    EXPECT_EQ(e.code(), ErrorCode::QUEUES);
  }
  EXPECT_EQ(instance.system_configuration().queues, std::vector<unsigned>{0}) << "the init's queues stand";

  // The same queues with another power level are taken.
  instance.config_options(system::SystemConfiguration{.power_level = async::Policy::HIGH_THROUGHPUT, .queues = {0}});
  EXPECT_EQ(instance.system_configuration().power_level, async::Policy::HIGH_THROUGHPUT);
}

// A prologue that throws leaves the instance reconfigurable: nothing ran and nothing is held, so a corrected
// configuration runs. An impossible explicit core throws `ConfigError` (`isolation`) before any cgroup is touched,
// so no root is needed.
TEST(Configuration, AFailedPrologueLeavesTheInstanceReconfigurable) {
  Commpass instance = Commpass::init(
      "lo", {}, Commpass::Options{.system = {.isolation_level = system::IsolationLevel::BALANCED, .cores = {9999}}});
  (void) instance.timeout(1ms, async::Policy::LOW_POWER, [&] { instance.stop(); });

  try {
    instance.run();
    FAIL() << "core 9999";
  } catch (const ConfigError &e) {
    EXPECT_EQ(e.code(), ErrorCode::ISOLATION);
  }
  EXPECT_FALSE(system::Placement::isolation_held()) << "nothing held after the refusal";

  // Not `config-after-run`: nothing ran.
  instance.config_options(system::SystemConfiguration{.isolation_level = system::IsolationLevel::NONE});
  EXPECT_EQ(instance.system_configuration().isolation_level, system::IsolationLevel::NONE);
  (void) instance.timeout(1ms, async::Policy::LOW_POWER, [&] { instance.stop(); });
  instance.run();  // the corrected configuration runs
}
