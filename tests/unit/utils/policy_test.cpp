#include "utils/error.h"
#include "utils/policy.h"

#include <chrono>
#include <gtest/gtest.h>
#include <stdexcept>

using namespace commpass::async;
using namespace std::chrono_literals;

TEST(Policy, AutoResolvesByInterval) {
  EXPECT_EQ(resolve(Policy::AUTO, 50us), Policy::HIGH_THROUGHPUT);
  EXPECT_EQ(resolve(Policy::AUTO, 5ms), Policy::BALANCED);
  EXPECT_EQ(resolve(Policy::AUTO, 1s), Policy::LOW_POWER);
  EXPECT_EQ(resolve(Policy::LOW_POWER, 50us), Policy::LOW_POWER);
  // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): a value no enumerator has is the case under test
  EXPECT_THROW((void) resolve(static_cast<Policy>(42), 1ms), commpass::ConfigError);
}
