#include "backends/udp/backend.h"
#include "commpass.h"
#include "counting_new.h"
#include "net/socket.h"
#include "peers.h"
#include "system/cluster.h"
#include "system/nic/network_interface.h"
#include "utils/error.h"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <gtest/gtest.h>
#include <net/if.h>
#include <netinet/in.h>
#include <regex>
#include <string>
#include <sys/socket.h>
#include <thread>

using namespace commpass;
using namespace std::chrono_literals;

// The UDP multicast group on the loopback, no root. The loopback delivers a
// multicast datagram to a socket that joined the group on it. It lists the
// group in /proc/net/igmp while the membership holds.
namespace {
const net::IpAddress GROUP("239.255.13.254");

/** /proc/net/igmp prints a group as the host-order hex of its network-order word: 239.255.13.254 is FE0DFFEF on a
 * little-endian host. */
const std::string GROUP_HEX = "FE0DFFEF";

bool igmp_lists(const std::string &device, const std::string &group_hex) {
  std::ifstream igmp("/proc/net/igmp");
  std::string line;
  std::string current;
  const std::regex header(R"(^\d+\s+(\S+)\s*:)");

  while (std::getline(igmp, line)) {
    std::smatch match;
    if (std::regex_search(line, match, header)) {
      current = match[1];
      continue;
    }
    if (current == device && line.contains(group_hex)) {
      return true;
    }
  }

  return false;
}

Commpass node(const Commpass::RemoteNodesList &peers, std::uint16_t port) {
  return Commpass::init("lo", peers,
                        Commpass::Options{.backend = backends::Kind::UDP, .port = port, .udp_multicast_group = GROUP});
}
}  // namespace

TEST(UdpMulticast, AGroupIsJoinedAndLeftOnTheLoopback) {
  // A group of this test's own (239.255.13.253: FD0DFFEF), so another holder of the backend's group cannot fail it.
  const net::IpAddress own("239.255.13.253");
  const std::string own_hex = "FD0DFFEF";
  const net::Socket socket(AF_INET, SOCK_DGRAM, 0);
  const unsigned loopback = if_nametoindex("lo");
  ASSERT_NE(loopback, 0U);

  const bool before = igmp_lists("lo", own_hex);
  socket.join_multicast(own, loopback);
  EXPECT_TRUE(igmp_lists("lo", own_hex));
  socket.leave_multicast(own, loopback);
  EXPECT_EQ(igmp_lists("lo", own_hex), before) << "the membership's delta: joined, then left";
}

// A group outside 224.0.0.0/4 throws `ConfigError` (`udp-multicast-group`) at init. It is not joined or silently
// broadcast.
TEST(UdpMulticast, ANonMulticastGroupIsRefusedByCode) {
  try {
    (void) Commpass::init("lo", {},
                          Commpass::Options{.backend = backends::Kind::UDP,
                                            .port = 13611,
                                            .udp_multicast_group = net::IpAddress("10.0.0.1")});
    FAIL() << "a unicast address as the group";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::UDP_MULTICAST_GROUP);
    EXPECT_NE(std::string(error.what()).find("224.0.0.0/4"), std::string::npos) << error.what();
  }
}

// Two processes of one cluster on different ports take the unicast loop on every node, since one datagram cannot
// reach two ports. `is_group()` says false, and multicast still reaches the peer.
TEST(UdpMulticast, TwoInstancesOnTwoPortsTakeTheLoop) {
  const Commpass::RemoteNodesList peers{{"a", "127.0.0.1:13612"}, {"b", "127.0.0.1:13613"}};
  std::atomic<Commpass *> responder{nullptr};
  std::atomic<bool> got{false};
  std::atomic<bool> responder_group{true};

  std::thread thread([&] {
    Commpass instance = node(peers, 13613);
    responder_group = instance.backend().multicast() != nullptr && instance.backend().multicast()->is_group();

    instance.receive<std::uint64_t>([](net::Position, const std::uint64_t &) { return true; },
                                    [&](net::Position, std::uint64_t &received) {
                                      got = (received == 42);
                                      instance.stop();
                                    });

    responder.store(&instance);
    instance.run();
    responder.store(nullptr);
  });

  Commpass sender = node(peers, 13612);
  ASSERT_NE(sender.backend().multicast(), nullptr) << "two ports: the unicast loop is a multicast object";
  EXPECT_FALSE(sender.backend().multicast()->is_group()) << "two ports: the unicast loop, not a group";

  const auto until = std::chrono::steady_clock::now() + 5s;
  while (responder.load() == nullptr && std::chrono::steady_clock::now() < until) {
    std::this_thread::sleep_for(1ms);
  }

  std::uint64_t value = 42;
  sender.backend().multicast(value);
  while (!got.load() && std::chrono::steady_clock::now() < until) {
    (void) sender.step(10ms);
  }

  // The timeout path alone stops the responder. On the other path its routine stopped it and run() is returning.
  if (!got.load()) {
    if (Commpass *instance = responder.load(); instance != nullptr) {
      instance->stop();
    }
  }
  thread.join();

  EXPECT_TRUE(got.load()) << "the loop reached the peer on its own port";
  EXPECT_FALSE(responder_group.load());
}

// The unicast loop's destinations are the remotes, fixed after discovery: nothing is allocated per multicast.
TEST(UdpMulticast, TheLoopAllocatesNothingPerMulticast) {
  if (!test_support::counting()) {
    GTEST_SKIP() << "the counting operator new is off under a sanitizer";
  }

  const Commpass::RemoteNodesList peers{{"a", "127.0.0.1:13616"}, {"b", "127.0.0.1:13617"}};
  std::atomic<Commpass *> responder{nullptr};
  std::thread thread([&] {
    Commpass instance = node(peers, 13617);
    responder.store(&instance);
    instance.run();
    responder.store(nullptr);
  });

  Commpass sender = node(peers, 13616);
  ASSERT_NE(sender.backend().multicast(), nullptr) << "two ports: the unicast loop is a multicast object";
  ASSERT_FALSE(sender.backend().multicast()->is_group()) << "two ports: the unicast loop, not a group";

  const auto until = std::chrono::steady_clock::now() + 5s;
  while (responder.load() == nullptr && std::chrono::steady_clock::now() < until) {
    std::this_thread::sleep_for(1ms);
  }

  for (int round = 0; round < 10; ++round) {  // the warm-up: the arena's slots, the logger's first lines
    std::uint64_t value = 1;
    (void) sender.backend().multicast(value);
    (void) sender.step(1ms);
  }

  const std::uint64_t before = test_support::allocations();
  std::uint64_t value = 2;
  (void) sender.backend().multicast(value);
  EXPECT_EQ(test_support::allocations() - before, 0U) << "a multicast on the loop allocated";

  if (Commpass *instance = responder.load(); instance != nullptr) {
    instance->stop();
  }
  thread.join();
}

namespace {
struct CountingSink : backends::FrameSink {
  std::size_t frames{0};

  void operator()(net::Frame<> & /*frame*/) override { ++frames; }
};
}  // namespace

// A datagram from a stranger to the cluster's group and port is dropped as foreign, like any other from a stranger.
// The backend is built directly, since a single-node instance has no backend. It has one remote on the same port at
// another address, so the decision is the group and the socket joins it on lo.
TEST(UdpMulticast, AStrangersGroupDatagramIsDropped) {
  system::Cluster cluster{std::string("lo")};
  system::NetworkInterface loopback{std::string("lo")};
  test_support::assign_positions(cluster, {{.name = "far", .ip = "10.99.0.7", .port = 13614}});
  cluster.add_remote(test_support::make_remote({.name = "far", .ip = "10.99.0.7", .port = 13614}));
  cluster.local().set_port(13614);
  backends::udp::Backend backend(cluster, loopback, 0, GROUP, std::nullopt);

  ASSERT_NE(backend.multicast(), nullptr) << backend.multicast_decision().reason;
  EXPECT_TRUE(backend.multicast()->is_group()) << backend.multicast_decision().reason;
  EXPECT_TRUE(igmp_lists("lo", GROUP_HEX)) << "the backend joined the group on its interface";

  const net::Socket stranger(AF_INET, SOCK_DGRAM, 0);
  stranger.set_multicast_interface(if_nametoindex("lo"));
  sockaddr_in destination{};
  destination.sin_family = AF_INET;
  destination.sin_port = htons(13614);
  destination.sin_addr.s_addr = inet_addr("239.255.13.254");
  const char bytes[40] = {};
  ASSERT_EQ(::sendto(stranger.fd(), bytes, sizeof(bytes), 0, reinterpret_cast<const sockaddr *>(&destination),
                     sizeof(destination)),
            static_cast<ssize_t>(sizeof(bytes)));

  CountingSink sink;
  const auto until = std::chrono::steady_clock::now() + 2s;
  while (backend.stats().foreign == 0 && std::chrono::steady_clock::now() < until) {
    (void) backend.poll(8, sink);
    std::this_thread::sleep_for(1ms);
  }

  EXPECT_EQ(backend.stats().foreign, 1U) << "the stranger's datagram reached the socket and was dropped as foreign";
  EXPECT_EQ(sink.frames, 0U);
}
