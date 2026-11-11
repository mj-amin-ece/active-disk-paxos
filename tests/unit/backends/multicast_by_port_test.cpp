#include "backends/multicast_by_port.h"

#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace commpass;
using backends::decide_multicast_by_port;
using backends::MulticastMode;

namespace {
const net::IpAddress GROUP("239.255.13.254");
constexpr std::uint16_t OWN = 13254;
}  // namespace

// One datagram or frame cannot reach two ports, on the UDP backend and on the
// AF_XDP backend alike. A cluster whose processes listen on different ports
// takes the unicast loop whatever the option says. The reason names the first
// odd peer and both ports.
TEST(MulticastByPort, MixedPortsTakeTheUnicastLoop) {
  const std::vector<std::pair<net::Position, std::uint16_t>> peers{{net::Position{1}, OWN}, {net::Position{2}, 13303}};
  const auto with_group = decide_multicast_by_port(GROUP, OWN, peers);
  EXPECT_EQ(with_group.mode, MulticastMode::UNICAST_LOOP);
  EXPECT_NE(with_group.reason.find("13303"), std::string::npos) << with_group.reason;
  EXPECT_NE(with_group.reason.find("13254"), std::string::npos) << with_group.reason;
  EXPECT_EQ(decide_multicast_by_port(std::nullopt, OWN, peers).mode, MulticastMode::UNICAST_LOOP)
      << "without a group too";
}

TEST(MulticastByPort, AGroupWhenSetAndThePortsAgree) {
  const std::vector<std::pair<net::Position, std::uint16_t>> peers{{net::Position{1}, OWN}, {net::Position{2}, OWN}};
  const auto decision = decide_multicast_by_port(GROUP, OWN, peers);
  EXPECT_EQ(decision.mode, MulticastMode::GROUP);
  EXPECT_NE(decision.reason.find("239.255.13.254"), std::string::npos) << decision.reason;
  EXPECT_EQ(decide_multicast_by_port(GROUP, OWN, {}).mode, MulticastMode::GROUP)
      << "a cluster of one joins too: a stranger's datagram is still dropped as foreign";
}

TEST(MulticastByPort, TheLimitedBroadcastWithoutAGroup) {
  const std::vector<std::pair<net::Position, std::uint16_t>> peers{{net::Position{1}, OWN}};
  const auto decision = decide_multicast_by_port(std::nullopt, OWN, peers);
  EXPECT_EQ(decision.mode, MulticastMode::BROADCAST);
  EXPECT_NE(decision.reason.find("broadcast"), std::string::npos) << decision.reason;
}
