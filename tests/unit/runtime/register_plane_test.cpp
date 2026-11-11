#include "probe_backend.h"
#include "runtime/loop.h"
#include "runtime/registers/core.h"
#include "runtime/registers/engine.h"
#include "runtime/registers/register.h"
#include "system/cluster.h"
#include "utils/error.h"

#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <string>

using namespace commpass;
using namespace register_test;

namespace {
/** One engine over a ProbeBackend (no one-sided plane) and one fabricated peer: two replicas. */
struct Rig {
  system::Cluster cluster{std::string("lo")};
  ProbeBackend backend;
  runtime::Loop loop{&backend};
  std::optional<registers::Engine> engine;

  Rig() {
    test_support::assign_positions(cluster, {{.name = "peer-0", .ip = "10.1.2.3"}});
    cluster.add_remote(make_remote(net::IpAddress("10.1.2.3"), "peer-0"));
    engine.emplace(&backend, cluster, loop);
  }
};
}  // namespace

// The default plane is AUTO, which takes the one-sided plane when every gate
// holds and the message plane otherwise. A ProbeBackend has no one-sided
// plane, so the message plane it is, and the handle says so.
TEST(RegisterPlane, AutoTakesTheMessagePlaneWithoutRdma) {
  Rig rig;
  const auto id = rig.engine->create("auto", 8, registers::RegisterOptions{});  // the default: AUTO
  EXPECT_EQ(rig.engine->plane_of(id), registers::Plane::MESSAGE);
  const registers::Register<std::uint64_t> reg{*rig.engine, id};
  EXPECT_EQ(reg.plane(), registers::Plane::MESSAGE);
}

// An explicit ONE_SIDED still throws the gate's error: `ConfigError` (`plane-unsupported`) when the plane is missing,
// `ConfigError` (`register-config`) when the register breaks a rule. The shape gate runs first.
TEST(RegisterPlane, AnExplicitOneSidedPlaneStillThrowsItsGate) {
  Rig rig;
  try {
    (void) rig.engine->create("explicit", 8, {.plane = registers::Plane::ONE_SIDED});
    FAIL() << "no one-sided plane here";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::PLANE_UNSUPPORTED);
  }

  try {
    (void) rig.engine->create("shape", 2, {.plane = registers::Plane::ONE_SIDED});
    FAIL() << "two bytes are not a word";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::REGISTER_CONFIG) << "the shape gate runs first";
  }
}

// The gate names the first failure, so AUTO's log line and the explicit
// plane's error say the same thing.
TEST(RegisterPlane, TheGateNamesTheFirstFailure) {
  Rig rig;
  const auto gate = rig.engine->one_sided_gate(8);
  ASSERT_TRUE(gate.has_value());
  EXPECT_TRUE(gate->plane_missing);
  EXPECT_EQ(gate->reason, "the backend has no one-sided plane");

  const auto shape = rig.engine->one_sided_gate(2);
  ASSERT_TRUE(shape.has_value());
  EXPECT_FALSE(shape->plane_missing);
  EXPECT_EQ(shape->reason, "one-sided registers are exactly one 8-byte word");
}
