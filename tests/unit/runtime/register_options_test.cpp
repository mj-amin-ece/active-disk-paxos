#include "probe_backend.h"
#include "runtime/loop.h"
#include "runtime/registers/core.h"
#include "runtime/registers/engine.h"
#include "system/cluster.h"
#include "utils/error.h"

#include <chrono>
#include <cstddef>
#include <gtest/gtest.h>
#include <limits>
#include <optional>
#include <string>

using namespace commpass;
using namespace register_test;
using namespace std::chrono_literals;

namespace {
/** One engine over a ProbeBackend and one fabricated peer: two replicas, the message plane. */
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

/** The message of the `register-config` refusal that creating a register with `options` must give. */
std::string refusal_of(const registers::RegisterOptions &options) {
  Rig rig;
  try {
    (void) rig.engine->create("refused", 8, options);
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::REGISTER_CONFIG);
    // A refused register leaves nothing behind: the name is free for a register with valid options.
    EXPECT_NO_THROW((void) rig.engine->create("refused", 8, registers::RegisterOptions{}));
    return error.what();
  }

  ADD_FAILURE() << "the register was created";
  return {};
}
}  // namespace

// The engine clamps the measured resend interval between the floor and the ceiling. A floor above the ceiling makes
// that clamp undefined, so the creation throws `ConfigError` (`register-config`) and names both values.
TEST(RegisterOptions, AFloorAboveTheCeilingIsRefused) {
  const std::string message = refusal_of({.retransmit_floor = 3000us, .retransmit = 2ms});
  EXPECT_NE(message.find("retransmit_floor"), std::string::npos) << message;
  EXPECT_NE(message.find("3000 us"), std::string::npos) << message;
  EXPECT_NE(message.find("2 ms"), std::string::npos) << message;
}

// The two bounds may meet: the interval is then that one value.
TEST(RegisterOptions, AFloorEqualToTheCeilingIsAccepted) {
  Rig rig;
  EXPECT_NO_THROW((void) rig.engine->create("flat", 8, {.retransmit_floor = 2000us, .retransmit = 2ms}));
}

// The ceiling is the interval of the retransmission cron before the first sample. The loop cannot run a cron of no
// period, so a ceiling of zero or less is refused.
TEST(RegisterOptions, ACeilingThatIsNotPositiveIsRefused) {
  EXPECT_NE(refusal_of({.retransmit_floor = 0us, .retransmit = 0ms}).find("retransmit is 0 ms"), std::string::npos);
  EXPECT_NE(refusal_of({.retransmit = -1ms}).find("retransmit is -1 ms"), std::string::npos);
}

// The floor is the least interval a short round trip can give that cron, so it is positive too.
TEST(RegisterOptions, AFloorThatIsNotPositiveIsRefused) {
  EXPECT_NE(refusal_of({.retransmit_floor = 0us}).find("retransmit_floor is 0 us"), std::string::npos);
  EXPECT_NE(refusal_of({.retransmit_floor = -5us}).find("retransmit_floor is -5 us"), std::string::npos);
}

// The give-up bound is `give_up_after` ceilings, held in nanoseconds. A count that takes the product past what the
// clock's duration holds is refused: the bound would overflow.
TEST(RegisterOptions, AGiveUpBoundThatOverflowsIsRefused) {
  const std::string message = refusal_of({.give_up_after = std::numeric_limits<std::size_t>::max()});
  EXPECT_NE(message.find("give_up_after"), std::string::npos) << message;
  EXPECT_NE(message.find("5 ms"), std::string::npos) << message;
  const std::string ceiling = refusal_of({.retransmit = std::chrono::milliseconds::max()});
  EXPECT_NE(ceiling.find("give_up_after"), std::string::npos) << ceiling;
}

// The backed-off interval doubles up to the ceiling, so twice the ceiling must fit the nanosecond clock too.
TEST(RegisterOptions, ACeilingWhoseDoublingOverflowsIsRefused) {
  const auto longest = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::nanoseconds::max());
  const std::string message = refusal_of({.retransmit = (longest / 2) + 1ms, .give_up_after = 0});
  EXPECT_NE(message.find("retransmit"), std::string::npos) << message;
  Rig rig;
  EXPECT_NO_THROW((void) rig.engine->create("long", 8, {.retransmit = longest / 4, .give_up_after = 0}));
}

// A count of zero keeps its documented meaning, no bound on the silence, and the defaults pass.
TEST(RegisterOptions, ZeroCeilingsOfSilenceAndTheDefaultsAreAccepted) {
  Rig rig;
  EXPECT_NO_THROW((void) rig.engine->create("hasty", 8, {.give_up_after = 0}));
  EXPECT_NO_THROW((void) rig.engine->create("defaults", 8, registers::RegisterOptions{}));
}
