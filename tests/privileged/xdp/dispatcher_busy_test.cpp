// The dispatcher's attach may meet the interface held for a moment, by a probe of this process on another thread
// or of another process. It waits the holder out, bounded, as the probe itself does. Beside a program that stays,
// the attach throws `EnvironmentError` (`xdp-attach`) and names the program's id. Without the wait, two instances
// registering kernel-side routines at once abort with "Device or resource busy".
#include "utils/error.h"
#include "xdp/attach_mode.h"
#include "xdp/programs/dispatcher.h"
#include "xdp_access.h"
#include "xdp_hold.h"

#include <bpf/libbpf.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <gtest/gtest.h>
#include <linux/if_link.h>
#include <memory>
#include <net/if.h>
#include <string>
#include <thread>
#include <unistd.h>

using namespace commpass;
using namespace std::chrono_literals;

TEST(DispatcherAttach, WaitsOutAProbeThatHoldsTheInterfaceForAMoment) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "the dispatcher attaches to lo, which requires root";
  }

  const int loopback = static_cast<int>(if_nametoindex("lo"));
  std::atomic<bool> attached{false};
  std::thread holder([&] { test_support::hold_probe(loopback, 150ms, attached); });
  ASSERT_TRUE(test_support::wait_attached(attached)) << "the holder's attach failed";  // the probe is attached now

  const auto start = std::chrono::steady_clock::now();
  std::shared_ptr<xdp::Dispatcher> dispatcher;
  EXPECT_NO_THROW(dispatcher = xdp::Dispatcher::shared(loopback, system::XdpSupport::SKB))
      << "a moment's holder is waited out, not refused";

  holder.join();
  ASSERT_NE(dispatcher, nullptr);
  EXPECT_GE(std::chrono::steady_clock::now() - start, 80ms) << "it attached while the probe held the interface";
  EXPECT_NE(test_support::XdpAccess::link_fd(*dispatcher), -1);
}

TEST(DispatcherAttach, AProgramThatStaysIsRefusedByName) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "the dispatcher attaches to lo, which requires root";
  }

  const int loopback = static_cast<int>(if_nametoindex("lo"));
  std::atomic<bool> attached{false};
  std::thread holder([&] { test_support::hold_probe(loopback, 1500ms, attached); });  // past the window (a second)
  ASSERT_TRUE(test_support::wait_attached(attached)) << "the holder's attach failed";

  try {
    const auto dispatcher = xdp::Dispatcher::shared(loopback, system::XdpSupport::SKB);
    FAIL() << "attached beside a program that stayed";
  } catch (const EnvironmentError &error) {
    EXPECT_EQ(error.code(), ErrorCode::XDP_ATTACH);
    const std::string what = error.what();
    EXPECT_NE(what.find("stayed for"), std::string::npos) << what;
    EXPECT_NE(what.find("already attached"), std::string::npos) << what;
  }
  holder.join();
}
