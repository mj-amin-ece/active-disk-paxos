// A transmit the backend refuses at the time of the send never unwinds the loop: it is dropped, counted and
// returned as false. A send of a packet this backend did not create throws `LogicError` (`foreign-buffer`).
#include "backends/backend.h"
#include "backends/udp/backend.h"
#include "mem/buffered_arena.h"
#include "net/header/frame_header.h"
#include "net/packet.h"
#include "peers.h"
#include "privilege.h"
#include "shell.h"
#include "system/cluster.h"
#include "system/nic/network_interface.h"
#include "utils/error.h"

#include <array>
#include <cstdint>
#include <gtest/gtest.h>
#include <string>
#include <unistd.h>

using namespace commpass;
using test_support::shell;

namespace {
struct Probe {
  std::uint64_t value;
};

// A netfilter drop on the output hook: the kernel fails sendto with EPERM. That is the one deterministic
// refusal of a datagram from a socket bound to a device. A route that says unreachable does not refuse: with the
// device bound the kernel assumes the destination is on link, and the send "succeeds" into the void.
struct DropRule {
  bool added;

  DropRule()
      : added(
            shell(
                "nft add table ip cptest >/dev/null 2>&1 && nft 'add chain ip cptest out { type filter hook output priority 0 ; }' >/dev/null 2>&1 && "
                "nft add rule ip cptest out ip daddr 10.99.0.7 drop >/dev/null 2>&1")
            == 0) {}

  ~DropRule() {
    if (added) {
      shell("nft delete table ip cptest >/dev/null 2>&1");
    }
  }

  DropRule(const DropRule &) = delete;
  DropRule &operator=(const DropRule &) = delete;
};

// A cluster built by hand around a real UDP backend on lo: a peer the kernel refuses (far) and one it serves (near).
struct Rig {
  system::Cluster cluster{std::string("lo")};
  system::NetworkInterface lo{std::string("lo")};
  backends::udp::Backend backend;
  net::Position far, near;

  Rig()
      : backend((test_support::assign_positions(
                     cluster, {{.name = "far", .ip = "10.99.0.7"}, {.name = "near", .ip = "127.0.0.1", .port = 13590}}),
                 cluster.add_remote(test_support::make_remote({.name = "far", .ip = "10.99.0.7"})),
                 cluster.add_remote(test_support::make_remote({.name = "near", .ip = "127.0.0.1", .port = 13590})),
                 cluster),
                lo, 0, std::nullopt),
        far(cluster.position("far")), near(cluster.position("near")) {}
};
}  // namespace

TEST(UdpSendRefused, ARefusedTransmitReturnsFalseAndCounts) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "needs root (a netfilter rule)";
  }
  const DropRule rule;
  if (!rule.added) {
    GTEST_SKIP() << "cannot add a netfilter rule here";
  }

  Rig rig;
  Probe probe{1};
  EXPECT_FALSE(rig.backend.send(rig.far, probe)) << "EPERM from the filter is a refusal, not an exception";
  EXPECT_EQ(rig.backend.stats().send_drops, 1U);
  EXPECT_FALSE(rig.backend.send(rig.far, probe));
  EXPECT_EQ(rig.backend.stats().send_drops, 2U);
}

// Twice the pool in refusals would throw `ConfigError` (`capacity`) if a refusal leaked its slot.
TEST(UdpSendRefused, ASendAfterARefusalStillWorksAndNoSlotLeaks) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "needs root (a netfilter rule)";
  }
  const DropRule rule;
  if (!rule.added) {
    GTEST_SKIP() << "cannot add a netfilter rule here";
  }

  Rig rig;
  Probe probe{1};
  for (int i = 0; i < 2 * mem::BufferedArena::SEND_BUFFERS; ++i) {
    EXPECT_FALSE(rig.backend.send(rig.far, probe));
  }

  EXPECT_EQ(rig.backend.stats().send_drops, static_cast<std::uint64_t>(2 * mem::BufferedArena::SEND_BUFFERS));
  EXPECT_TRUE(rig.backend.send(rig.near, probe)) << "a send to a reachable peer after the refusals";
}

// The send throws `LogicError` (`foreign-buffer`) before anything is sent, so no drop is counted.
TEST(UdpSendRefused, AForeignPacketIsRefusedByCode) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  std::array<std::uint8_t, 64> elsewhere{};
  net::Packet<mem::ViewBuffer> foreign(mem::ViewBuffer(elsewhere.data(), elsewhere.size()), net::FrameHeader::size);

  try {
    (void) rig.backend.send(rig.near, foreign);
    FAIL() << "a foreign packet was sent";
  } catch (const LogicError &error) {
    EXPECT_EQ(error.code(), ErrorCode::FOREIGN_BUFFER);
  }
  EXPECT_EQ(rig.backend.stats().send_drops, 0U) << "a refusal by code is not a drop";
}
