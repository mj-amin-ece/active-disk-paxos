#include "commpass.h"
#include "two_process.h"
#include "utils/error.h"
#include "xdp/attach_mode.h"
#include "xdp/programs/dispatcher.h"
#include "xdp_access.h"
#include "xdp_hold.h"

#include <atomic>
#include <chrono>
#include <gtest/gtest.h>
#include <net/if.h>
#include <string>
#include <thread>
#include <unistd.h>

using namespace commpass;
using namespace std::chrono_literals;

// A busy interface (another process's XDP program attached) must not be read as "no XDP support". Read that way,
// an instance started next to a kernel-side demo silently loses AF_XDP and its kernel-side routines. A busy
// interface is an environment error that names the program, not a capability.
TEST(XdpProbe, ABusyInterfaceIsRefusedByNameNotReadAsNoSupport) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "attaching XDP programs needs root";
  }

  const int loopback = static_cast<int>(if_nametoindex("lo"));
  ASSERT_GT(loopback, 0);

  // Another process's program, held past the window. A probe that meets this process's own dispatcher returns its
  // mode, so the holder here is a foreign program.
  std::atomic<bool> attached{false};
  std::thread holder([&] { test_support::hold_probe(loopback, 1500ms, attached); });
  ASSERT_TRUE(test_support::wait_attached(attached)) << "the holder's attach failed";

  try {
    (void) xdp::probe_support(loopback, true);  // fresh: the busy interface must be seen, not a cached result
    FAIL() << "a probe on an interface holding another program must not answer NONE";
  } catch (const EnvironmentError &error) {
    EXPECT_EQ(error.code(), ErrorCode::XDP_ATTACH);
    EXPECT_NE(std::string(error.what()).find("stayed for"), std::string::npos) << error.what();
  }
  holder.join();
}

// Two processes on one host (UDP, RDMA) both init on the same interface at the same instant, and each init probes
// it. The loser's attach meets the winner's probe program for a few microseconds. That is a transient busy, not a
// holder, and both probes must return the interface's support. Refused, a data-path responder dies of it and its
// test hangs.
TEST(XdpProbe, ConcurrentProbesOfOneInterfaceBothSucceed) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "attaching XDP programs needs root";
  }

  const int loopback = static_cast<int>(if_nametoindex("lo"));
  ASSERT_GT(loopback, 0);
  static constexpr int ROUNDS = 40;

  test_support::Child other = test_support::spawn([loopback] {
    for (int i = 0; i < ROUNDS; ++i) {
      if (xdp::probe_support(loopback) == system::XdpSupport::NONE) {
        return 2;
      }
    }
    return 0;
  });

  for (int i = 0; i < ROUNDS; ++i) {
    EXPECT_NE(xdp::probe_support(loopback), system::XdpSupport::NONE) << "round " << i;
  }
  EXPECT_EQ(test_support::wait_exit(other, 60s), 0) << test_support::drain(other);
}

// The other order of the race: a probe reaching the interface after this process's dispatcher attached. Two
// instances registering at once give it: thread A probes and attaches, then B's probe meets A's link. The probe
// returns the dispatcher's mode at once. It does not retry against this process's own program for the whole window
// and refuse it as a holder.
TEST(XdpProbe, AProbeMeetingThisProcessesDispatcherAnswersItsModeAtOnce) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "attaches to lo, which requires root";
  }

  const int loopback = static_cast<int>(if_nametoindex("lo"));
  const auto dispatcher = commpass::xdp::Dispatcher::shared(loopback, commpass::system::XdpSupport::SKB);

  const auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(commpass::xdp::probe_support(loopback, true), commpass::system::XdpSupport::SKB)
      << "fresh: past the cache, the dispatcher's own mode";
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(200))
      << "it retried against its own dispatcher";
  EXPECT_NE(test_support::XdpAccess::link_fd(*dispatcher), -1) << "the dispatcher stayed";
}
