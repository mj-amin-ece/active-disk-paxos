#include "commpass.h"

#include <chrono>
#include <cstdlib>
#include <gtest/gtest.h>
#include <net/if.h>
#include <unistd.h>

using namespace commpass;
using namespace std::chrono_literals;

// The handle returned by Commpass::timeout is a value naming an entry of the loop's timer table, which never
// relocates. A handle that pointed into a std::vector would dangle once the next registration reallocated it. A
// `reset()` after a second timeout would then be a use-after-free. The asan build of this test is the pin. The
// debug build checks that the first timeout is the one that fires.
TEST(TimeoutHandle, SurvivesLaterRegistrations) {
  const char *iface_env = std::getenv("COMMPASS_TEST_IFACE");
  if (iface_env == nullptr || if_nametoindex(iface_env) == 0 || geteuid() != 0) {
    GTEST_SKIP() << "needs root and COMMPASS_TEST_IFACE";
  }

  Commpass instance = Commpass::init(std::string(iface_env));
  int fired = 0;
  async::TimerHandle first = instance.timeout(20ms, async::Policy::LOW_POWER, [&] { ++fired; });
  for (int i = 0; i < 64; ++i) {
    (void) instance.timeout(10s, async::Policy::LOW_POWER, [] {});
  }

  // With a vector behind timeout(), `first` would point into freed storage here.
  first.reset();
  EXPECT_TRUE(first.valid());
  EXPECT_TRUE(first.armed());
  EXPECT_LT(first.elapsed(), 1s);

  (void) instance.timeout(100ms, async::Policy::LOW_POWER, [&] { instance.stop(); });
  instance.run();
  EXPECT_EQ(fired, 1);
  EXPECT_FALSE(first.armed());
}
