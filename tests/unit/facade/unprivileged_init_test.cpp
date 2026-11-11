// Init without root. A single node without kernel-side routines and a UDP-only program never probe the interface
// for XDP support, so they run as the user. The probe is the one step that attaches a program and needs root. Two
// instances live in one process when each binds its own port. `just check` runs this binary as the user; the one
// skip is the kernel rule of SO_BINDTODEVICE.
#include "backends/backend.h"
#include "commpass.h"
#include "loop_access.h"
#include "privilege.h"
#include "runtime/loop.h"
#include "state_access.h"
#include "utils/error.h"

#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <thread>
#include <typeindex>

using namespace commpass;

namespace {
struct Probe {
  std::uint32_t value;
};

struct Counter : commpass::State {
  std::uint64_t hits{0};
};
}  // namespace

TEST(Unprivileged, ASingleNodeOverUdpNeedsNoRoot) {
  auto instance = Commpass::init("lo");
  EXPECT_EQ(instance.cluster_size(), 1U);
  EXPECT_FALSE(instance.local_system().interface().xdp_probed())
      << "a single node without a kernel-side routine never probes";

  // Without a kernel-side routine a state stays plain memory: no BPF map backs it.
  const auto state = instance.create_state<Counter>();
  state->hits = 1;
  EXPECT_EQ(state->hits, 1U);
  EXPECT_EQ(test_support::StateAccess::map_fd(instance, typeid(Counter)), -1);
}

TEST(Unprivileged, TwoUdpInstancesInOneProcessExchangeAFrame) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  const Commpass::RemoteNodesList peers{{"a", "127.0.0.1:13600"}, {"b", "127.0.0.1:13601"}};
  // Each instance binds its own port. The second's init runs on another thread, because init runs discovery and
  // waits for the peer.
  std::optional<Commpass> node_b;
  std::thread second([&] {
    node_b.emplace(Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13601}));
  });
  auto node_a = Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13600});
  second.join();
  ASSERT_TRUE(node_b.has_value());
  EXPECT_FALSE(node_a.local_system().interface().xdp_probed()) << "UDP asked for: no probe";
  EXPECT_FALSE(node_b->local_system().interface().xdp_probed());

  std::optional<Probe> got;
  node_b->receive<Probe>(true, [&](net::Position, Probe &received) { got = received; });
  Probe probe{5};
  EXPECT_TRUE(node_a.backend().send(node_a.cluster().position("b"), probe));
  for (int i = 0; i < 200 && !got.has_value(); ++i) {
    (void) node_b->step(std::chrono::milliseconds(10));
  }

  ASSERT_TRUE(got.has_value());
  EXPECT_EQ(got->value, 5U);
}

TEST(Unprivileged, AnEmptyInterfaceNameIsRefusedByCode) {
  try {
    (void) Commpass::init("");
    FAIL() << "an empty name";
  } catch (const ConfigError &e) {
    EXPECT_EQ(e.code(), ErrorCode::INVALID_OPTION);
  }
}

TEST(Unprivileged, AnUnknownInterfaceNameIsRefusedByCode) {
  try {
    (void) Commpass::init("no-such-interface-0");
    FAIL() << "an unknown name";
  } catch (const EnvironmentError &e) {
    EXPECT_EQ(e.code(), ErrorCode::NO_INTERFACE);
  }
}

TEST(Unprivileged, AnotherInterfaceIsDescribedOnRequestAndOnce) {
  auto instance = Commpass::init("lo");
  const system::NetworkInterface &loopback = instance.local_system().describe("lo");
  EXPECT_EQ(&loopback, &instance.local_system().interface()) << "the instance's interface is the one described at init";
  EXPECT_EQ(&instance.local_system().describe("lo"), &loopback) << "described once";

  try {
    (void) instance.local_system().describe("no-such-interface-0");
    FAIL() << "an unknown name";
  } catch (const EnvironmentError &e) {
    EXPECT_EQ(e.code(), ErrorCode::NO_INTERFACE);
  }
}

TEST(Unprivileged, TheBalancedGraceIsPlumbedFromTheOptions) {
  const auto instance = Commpass::init("lo", {}, Commpass::Options{.balanced_grace = std::chrono::microseconds(50)});
  EXPECT_EQ(test_support::LoopAccess::grace(instance), std::chrono::microseconds(50));

  const auto plain = Commpass::init("lo", {}, Commpass::Options{.port = 13604});
  EXPECT_EQ(test_support::LoopAccess::grace(plain), runtime::Loop::DEFAULT_GRACE);
}
