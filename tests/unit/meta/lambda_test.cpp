// The update's two forms: `(net::Position, Payload &)` and, when the routine wants the frame it rode in on,
// `(net::Position, Payload &, net::Frame<> &)`. Both are updates; only the second takes the frame. Checked at
// compile time, as the facade's templates check them.
#include "meta/lambda.h"
#include "net/frame.h"

#include <cstdint>
#include <gtest/gtest.h>

namespace {
struct Probe {
  std::uint64_t value;
};

using Two = decltype([](commpass::net::Position, Probe &) {});
using Three = decltype([](commpass::net::Position, Probe &, commpass::net::Frame<> &) {});
using WrongThird = decltype([](commpass::net::Position, Probe &, int) {});
}  // namespace

static_assert(commpass::meta::is_update<Two, Probe>);
static_assert(commpass::meta::is_update<Three, Probe>);
static_assert(!commpass::meta::is_update<WrongThird, Probe>);
static_assert(!commpass::meta::takes_frame<Two, Probe>);
static_assert(commpass::meta::takes_frame<Three, Probe>);

TEST(Lambda, TheTwoUpdateFormsAreTold) {
  EXPECT_TRUE((commpass::meta::takes_frame<Three, Probe>) );
  EXPECT_FALSE((commpass::meta::takes_frame<Two, Probe>) );
}
