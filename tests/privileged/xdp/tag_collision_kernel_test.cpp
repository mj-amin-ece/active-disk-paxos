#include "commpass.h"
#include "meta/condition.h"
#include "meta/expression.h"
#include "meta/payload_tag.h"
#include "meta/update.h"
#include "utils/error.h"

#include <cstdint>
#include <gtest/gtest.h>
#include <unistd.h>

using namespace commpass;

namespace {
struct Mine {
  std::uint32_t value;
};

struct Theirs {
  std::uint32_t value;
};

struct Shared : public commpass::State {
  int seen{};
  Shared() = default;
};
}  // namespace

// Forced: Theirs shares Mine's tag.
template<>
struct commpass::meta::payload_tag<Theirs> {
  static constexpr std::uint16_t value = commpass::meta::payload_tag<Mine>::value;
};

// Every registration with a colliding tag throws `ConfigError` (`payload-tag-collision`), the kernel-side forms
// included. A kernel-side routine of another type with the same tag would drop the user-space routine's frames
// before they reach it. The registration throws before any program is generated.
TEST(TagCollisionKernel, AKernelSideRoutineCannotTakeAnotherTypesTag) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "Commpass::init probes XDP support, which needs root";
  }

  Commpass instance = Commpass::init("lo");
  [[maybe_unused]] const auto shared =
      instance.create_state<Shared>();  // a kernel-side routine's program needs the state map
  instance.receive<Mine>([](net::Position, const Mine &) { return true; }, [](net::Position, Mine &) {});

  try {
    instance.receive_kernel<Theirs>(meta::Condition("{} == 1", &Theirs::value), {U("{} = 2", &Theirs::value)});
    FAIL() << "a kernel-side routine of another type with the same tag must be refused";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::PAYLOAD_TAG_COLLISION);
  }
}
