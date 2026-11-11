#include "backends/one_sided.h"
#include "utils/error.h"

#include <gtest/gtest.h>
#include <set>
#include <stdexcept>
#include <string_view>

using namespace commpass;

TEST(Error, CarriesACodeAndIsARuntimeError) {
  const ConfigError error(ErrorCode::QUEUES, "steering unavailable");
  EXPECT_EQ(error.code(), ErrorCode::QUEUES);
  EXPECT_STREQ(error.what(), "steering unavailable");
  const std::runtime_error &base = error;  // a catch site that names std::runtime_error still catches it
  EXPECT_STREQ(base.what(), "steering unavailable");
}

TEST(Error, ClassesAreDistinguishable) {
  try {
    throw EnvironmentError(ErrorCode::CGROUP_WRITE, "cpuset.cpus: EACCES");
  } catch (const ConfigError &) {
    FAIL() << "an EnvironmentError is not a ConfigError";
  } catch (const Error &error) {
    EXPECT_EQ(error.code(), ErrorCode::CGROUP_WRITE);
  }
}

TEST(Error, CodesHaveStableNames) {
  EXPECT_EQ(to_string(ErrorCode::QUEUES), "queues");
  EXPECT_EQ(to_string(ErrorCode::XDP_COMPILE), "xdp-compile");
}

// Every code has a kebab-case name, and the names are unique.
TEST(Error, EveryCodeHasAUniqueName) {
  std::set<std::string_view> names;
  for (int i = 0; i <= static_cast<int>(ErrorCode::INTERNAL); ++i) {
    const auto name = to_string(static_cast<ErrorCode>(i));
    EXPECT_NE(name, "unknown") << i;
    EXPECT_TRUE(names.insert(name).second) << name << " named twice";

    // Kebab case is lower-case letters, digits and dashes.
    for (const char character : name) {
      EXPECT_TRUE((character >= 'a' && character <= 'z') || (character >= '0' && character <= '9') || character == '-')
          << name;
    }
  }
}

TEST(Error, TheLandingRingCodeIsALogicErrors) {
  const LogicError error(ErrorCode::LANDING_RING_EXHAUSTED, "ring full");
  EXPECT_EQ(error.code(), ErrorCode::LANDING_RING_EXHAUSTED);
  EXPECT_EQ(commpass::to_string(error.code()), "landing-ring-exhausted");
}

// The codes that name the backend kind say "backend", not "transport".
TEST(Error, TheBackendCodesAreNamedByTheirWord) {
  EXPECT_EQ(commpass::to_string(commpass::ErrorCode::UNKNOWN_BACKEND), "unknown-backend");
  EXPECT_EQ(commpass::to_string(commpass::ErrorCode::BACKEND_UNAVAILABLE), "backend-unavailable");
  EXPECT_EQ(commpass::to_string(commpass::ErrorCode::DSL_FIELD), "dsl-field");
}
