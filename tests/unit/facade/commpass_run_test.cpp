// The exit paths of run(): the backend's counters are logged whether run() returns after stop() or leaves with an
// exception out of the loop.
#include "backends/backend.h"
#include "backends/udp/backend.h"
#include "commpass.h"
#include "privilege.h"
#include "udp_access.h"
#include "utils/error.h"
#include "utils/logger.h"

#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <thread>

using namespace commpass;

namespace {
struct Probe {
  std::uint32_t value;
};
}  // namespace

TEST(CommpassRun, TheCountersAreLoggedWhenRunThrowsToo) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  const Commpass::RemoteNodesList peers{{"a", "127.0.0.1:13620"}, {"b", "127.0.0.1:13621"}};
  std::optional<Commpass> node_b;
  std::thread second([&] {
    node_b.emplace(Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13621}));
  });
  auto node_a = Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13620});
  second.join();
  ASSERT_TRUE(node_b.has_value());

  // The first frame's routine pulls the socket from under the backend. The loop's next receive then fails with
  // ENOTSOCK, and run() throws `EnvironmentError` (`socket-io`).
  node_b->receive<Probe>(true, [&](net::Position, Probe &) {
    test_support::UdpAccess::replace_socket_with_devnull(dynamic_cast<backends::udp::Backend &>(node_b->backend()));
  });
  Probe probe{1};
  ASSERT_TRUE(node_a.backend().send(node_a.cluster().position("b"), probe));

  const LogLevel before = Logger::get().level();
  Logger::get().set_level(LogLevel::DEBUG);  // the counters' line is DEBUG when nothing was dropped
  testing::internal::CaptureStdout();
  try {
    node_b->run();
    (void) testing::internal::GetCapturedStdout();
    Logger::get().set_level(before);
    FAIL() << "run returned";
  } catch (const EnvironmentError &e) {
    const std::string captured = testing::internal::GetCapturedStdout();
    Logger::get().set_level(before);
    EXPECT_EQ(e.code(), ErrorCode::SOCKET_IO);
    EXPECT_NE(captured.find("backend: "), std::string::npos)
        << "the counters' line is missing on the throwing path: " << captured;
  }
}
