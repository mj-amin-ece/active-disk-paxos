#include "net/position.h"
#include "system/peer_list.h"
#include "utils/error.h"

#include <fmt/format.h>
#include <functional>
#include <gtest/gtest.h>
#include <string>
#include <vector>

using namespace commpass;

namespace {
system::Peer peer(const std::string &name, const std::string &address, std::uint16_t port, bool self = false) {
  return {.name = name, .endpoint = {net::IpAddress(address), port}, .is_self = self};
}
}  // namespace

// The position is the index in the peer list sorted by (IPv4, port), self included, so every node computes the
// same number for a peer.
TEST(Position, OrderIsByAddressThenPort) {
  const auto ordered = system::order_by_endpoint({peer("c", "10.0.0.3", 13254), peer("b2", "10.0.0.2", 13300),
                                                  peer("a", "10.0.0.1", 13254, true), peer("b1", "10.0.0.2", 13254)});

  ASSERT_EQ(ordered.size(), 4U);
  EXPECT_EQ(ordered[0].name, "a");
  EXPECT_EQ(ordered[1].name, "b1");
  EXPECT_EQ(ordered[2].name, "b2");
  EXPECT_EQ(ordered[3].name, "c");
  EXPECT_EQ(system::self_position(ordered), net::Position{0});
}

// Two nodes typed the same peers in a different order; the positions must still agree.
TEST(Position, PositionsDoNotDependOnTheListOrder) {
  const auto one = system::order_by_endpoint(
      {peer("a", "10.0.0.1", 13254), peer("b", "10.0.0.2", 13254, true), peer("c", "10.0.0.3", 13254)});
  const auto two = system::order_by_endpoint(
      {peer("c", "10.0.0.3", 13254, true), peer("a", "10.0.0.1", 13254), peer("b", "10.0.0.2", 13254)});

  for (std::size_t i = 0; i < one.size(); ++i) {
    EXPECT_EQ(one[i].name, two[i].name) << "position " << i;
  }
  EXPECT_EQ(system::self_position(one), net::Position{1});
  EXPECT_EQ(system::self_position(two), net::Position{2});
}

// The compare is on the host-order 32-bit address, so the first octet decides before the last: 10.200.0.1 sorts
// before 192.168.0.1.
TEST(Position, HostOrderNotByteOrder) {
  const auto ordered =
      system::order_by_endpoint({peer("x", "192.168.0.1", 13254), peer("y", "10.200.0.1", 13254, true)});
  EXPECT_EQ(ordered[0].name, "y");
  EXPECT_EQ(ordered[1].name, "x");
}

TEST(Position, AListWithoutSelfIsRefused) {
  const auto ordered = system::order_by_endpoint({peer("a", "10.0.0.1", 13254)});
  EXPECT_THROW((void) system::self_position(ordered), commpass::ConfigError);
}

TEST(Position, FormatsAsANumberAndHashes) {
  EXPECT_EQ(fmt::format("{}", net::Position{7}), "7");
  EXPECT_EQ(net::Position{7}.index(), 7U);
  EXPECT_TRUE(net::Position{7}.known());
  EXPECT_FALSE(net::Position{}.known());
  EXPECT_LT(net::Position{1}, net::Position{2});
  EXPECT_EQ(std::hash<net::Position>{}(net::Position{3}), std::hash<std::uint16_t>{}(3));
}
