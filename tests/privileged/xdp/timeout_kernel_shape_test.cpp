#include "commpass.h"
#include "meta/condition.h"
#include "meta/update.h"
#include "utils/error.h"

#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>
#include <unistd.h>

using namespace commpass;
using namespace std::chrono_literals;

namespace {
struct Probe {
  std::int32_t value;
};

struct Silence : public commpass::State {
  std::uint64_t expiries{};
  Silence() = default;
};
}  // namespace

// The timer callback of a kernel-side timeout has no packet. An expiry update that names a payload field throws
// `ConfigError` (`kernel-routine-shape`) before any program is generated, while one that names state fields alone
// is taken.
TEST(TimeoutKernelShape, AnExpiryUpdateNamingAPacketFieldIsRefused) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "attaching XDP needs root";
  }

  Commpass instance = Commpass::init("lo", {{"r", "127.0.0.1:13561"}},
                                     Commpass::Options{.backend = backends::Kind::UDP, .port = 13561});
  if (!instance.is_kernel_action_supported()) {
    GTEST_SKIP() << "no kernel-side routines on this interface";
  }

  const auto silence = instance.create_state<Silence>();
  try {
    (void) instance.timeout_kernel<Probe>(1s, C::none(), {U("{} = 1", &Probe::value)});
    FAIL() << "an expiry update naming a packet field must be refused";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::KERNEL_ROUTINE_SHAPE);
  }

  EXPECT_NO_THROW(
      (void) instance.timeout_kernel<Probe>(1s, C::none(), {U("{} = {} + 1", &Silence::expiries, &Silence::expiries)}));
}
