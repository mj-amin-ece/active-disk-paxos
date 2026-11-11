// The XDP probe's cache: one probe per interface per process, its result
// reused. A failure (no privilege, a busy interface) is not cached; `fresh`
// bypasses the cache.
#include "utils/error.h"
#include "xdp/attach_mode.h"

#include <bpf/libbpf.h>
#include <gtest/gtest.h>
#include <memory>
#include <net/if.h>

using namespace commpass;

TEST(XdpProbeCache, AProbeResultIsCachedPerInterfaceAndAFailureIsNot) {
  const int loopback = static_cast<int>(if_nametoindex("lo"));
  ASSERT_GT(loopback, 0);

  const std::size_t before = xdp::probe_attempts(loopback);
  bool probed = false;
  try {
    (void) xdp::probe_support(loopback);
    probed = true;
  } catch (const EnvironmentError &error) {
    EXPECT_EQ(error.code(), ErrorCode::XDP_ATTACH) << "as a user the attach is refused by name";
  }
  EXPECT_EQ(xdp::probe_attempts(loopback), before + 1);

  if (probed) {
    (void) xdp::probe_support(loopback);
    EXPECT_EQ(xdp::probe_attempts(loopback), before + 1) << "the result is cached";
    (void) xdp::probe_support(loopback, true);
    EXPECT_EQ(xdp::probe_attempts(loopback), before + 2) << "fresh bypasses the cache";
  } else {
    try {
      (void) xdp::probe_support(loopback);
      // The failure is the case under test, and the count below is the check.
      // NOLINTNEXTLINE(bugprone-empty-catch)
    } catch (const EnvironmentError &) {
    }
    EXPECT_EQ(xdp::probe_attempts(loopback), before + 2) << "a failure is not cached";
  }
}

TEST(XdpProbeCache, WhetherThisProcessMayAttachFollowsItsCapabilities) {
  // Root may; a plain user may not. (A capability-granted user would say yes
  // and probe; the test asserts the relation it can check.)
  if (geteuid() == 0) {
    EXPECT_TRUE(xdp::may_attach());
  } else {
    EXPECT_FALSE(xdp::may_attach());
  }
}

// The probe program is built from src/xdp/probe.c at build time; libbpf opens its bytes and finds its entry.
TEST(XdpProbe, TheProbeProgramOpensAndNamesItsEntry) {
  const auto bytes = xdp::probe_program();
  ASSERT_GT(bytes.size(), 4U);
  const std::unique_ptr<bpf_object, decltype(&bpf_object__close)> object(
      bpf_object__open_mem(bytes.data(), bytes.size(), nullptr), bpf_object__close);
  ASSERT_NE(object, nullptr);
  EXPECT_NE(bpf_object__find_program_by_name(object.get(), "xdp_main"), nullptr);
}
