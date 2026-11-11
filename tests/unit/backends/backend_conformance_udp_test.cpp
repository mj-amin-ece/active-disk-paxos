// The backend contract over UDP on the loopback: no root, since init probes
// nothing for UDP.
#include "backends/backend.h"
#include "backends/udp/backend.h"
#include "commpass.h"
#include "conformance.h"
#include "mem/arena_geometry.h"
#include "peers.h"
#include "privilege.h"
#include "system/cluster.h"
#include "two_process.h"
#include "utils/error.h"

#include <chrono>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <vector>

using namespace commpass;
using namespace std::chrono_literals;
using test_support::conformance::conformance;
using test_support::conformance::conformance_frames;
using test_support::conformance::conformance_sender;

TEST(BackendConformance, Udp) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  const Commpass::RemoteNodesList peers{{"r", "127.0.0.1:13541"}, {"s", "127.0.0.1:13542"}};
  auto child = test_support::spawn([&] { return conformance_sender("lo", peers, 13542, backends::Kind::UDP, "r"); });
  Commpass receiver =
      Commpass::init("lo", peers,
                     Commpass::Options{.backend = backends::Kind::UDP,
                                       .port = 13541,
                                       .bootstrap_timeout = test_support::conformance::BOOTSTRAP_BOUND});

  conformance(receiver);
  conformance_frames(receiver);
  test_support::conformance::conformance_capabilities(receiver);

  EXPECT_EQ(test_support::wait_exit(child, 10s), 0) << test_support::drain(child);
}

// A slot above the interface's MTU throws `ConfigError` (`slot-exceeds-mtu`) on UDP, since a datagram cannot exceed
// it. The loopback's MTU is 65536, so a 70000-byte slot tests the bound.
TEST(UdpGeometry, ASlotAboveTheMtuIsRefusedByName) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  system::Cluster cluster{"lo"};
  test_support::assign_positions(cluster, {});
  try {
    const backends::udp::Backend backend(cluster, cluster.local().interface(), 0, std::nullopt, std::nullopt, {},
                                         mem::ArenaGeometry{.slot_bytes = 70000});
    FAIL() << "a slot above the MTU was accepted";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::SLOT_EXCEEDS_MTU);
    const std::string what = error.what();
    EXPECT_NE(what.find("70000"), std::string::npos) << what;
    EXPECT_NE(what.find("65536"), std::string::npos) << what;
    EXPECT_NE(what.find("lo"), std::string::npos) << what;
  }
}

// A program that holds every receive slot gets `ConfigError` (`capacity`) at the next re-arm, never a silent stall
// of the receive path. Sixteen slots, eight armed: the ninth taken frame finds the pool empty.
TEST(UdpFrames, EveryReceiveSlotHeldIsRefusedByName) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  const Commpass::RemoteNodesList peers{{"r", "127.0.0.1:13551"}, {"s", "127.0.0.1:13552"}};
  auto child = test_support::spawn(
      [&] { return test_support::conformance::burst_sender("lo", peers, 13552, backends::Kind::UDP, "r"); });
  Commpass receiver =
      Commpass::init("lo", peers,
                     Commpass::Options{.backend = backends::Kind::UDP,
                                       .port = 13551,
                                       .arena = {.receive_slots = 16},
                                       .bootstrap_timeout = test_support::conformance::BOOTSTRAP_BOUND});

  std::vector<net::Held> held;
  receiver.receive<test_support::conformance::Numbered>(std::true_type{},
                                                        [&held](net::Position, test_support::conformance::Numbered &,
                                                                net::Frame<> &frame) { held.push_back(frame.take()); });

  std::optional<ConfigError> refused;
  const auto give_up = std::chrono::steady_clock::now() + 5s;
  while (!refused.has_value() && std::chrono::steady_clock::now() < give_up) {
    try {
      (void) receiver.step(10ms);
    } catch (const ConfigError &error) {
      refused = error;
    }
  }

  ASSERT_TRUE(refused.has_value()) << "every slot held, nothing refused (" << held.size() << " held)";
  EXPECT_EQ(refused->code(), ErrorCode::CAPACITY);
  EXPECT_NE(std::string(refused->what()).find("receive pool of 16 slots"), std::string::npos) << refused->what();
  EXPECT_GE(held.size(), 8U);
  EXPECT_EQ(receiver.backend().held_slots(), held.size());

  held.clear();
  EXPECT_EQ(receiver.backend().held_slots(), 0U);

  EXPECT_EQ(test_support::wait_exit(child, 10s), 0) << test_support::drain(child);
}
