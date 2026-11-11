#include "backends/rdma/multicast.h"
#include "net/address/ip_address.h"
#include "system/peer_list.h"

#include <array>
#include <cstring>
#include <fmt/format.h>
#include <gtest/gtest.h>
#include <vector>

using namespace commpass;

namespace {
std::vector<system::Endpoint> list(std::initializer_list<std::pair<const char *, std::uint16_t>> peers) {
  std::vector<system::Endpoint> endpoints;
  for (const auto &[address, port] : peers) {
    endpoints.push_back({.ip = net::IpAddress(address), .port = port});
  }
  return endpoints;
}
}  // namespace

// The sender of a multicast frame is its header's word, so the group address
// is what keeps another cluster's frames out. Each cluster joins its own
// group: the commpass prefix, then four low bytes from the cluster's sorted
// peer list, identical on every node of it. The Ethernet multicast MAC is made
// of those four low bytes.
TEST(MulticastGroup, EachClusterHasItsOwnGroupAndEveryNodeOfItTheSame) {
  const auto first = list({{"10.0.0.1", 13254}, {"10.0.0.2", 13254}, {"10.0.0.3", 13254}});
  const auto other_member = list({{"10.0.0.1", 13254}, {"10.0.0.2", 13254}, {"10.0.0.4", 13254}});
  const auto other_port = list({{"10.0.0.1", 13254}, {"10.0.0.2", 13254}, {"10.0.0.3", 13300}});

  const auto first_group = backends::rdma::MulticastChannel::group_gid(first);
  EXPECT_EQ(std::memcmp(first_group.raw, backends::rdma::MulticastChannel::group_gid(first).raw, 16), 0)
      << "deterministic";
  EXPECT_NE(std::memcmp(first_group.raw, backends::rdma::MulticastChannel::group_gid(other_member).raw, 16), 0)
      << "another member";
  EXPECT_NE(std::memcmp(first_group.raw, backends::rdma::MulticastChannel::group_gid(other_port).raw, 16), 0)
      << "another port";

  const std::array<std::uint8_t, 12> prefix{0xff, 0x12, 0x60, 0x1b, 'c', 'o', 'm', 'm', 'p', 'a', 's', 's'};
  EXPECT_EQ(std::memcmp(first_group.raw, prefix.data(), prefix.size()), 0)
      << "a link-local-scope group with the commpass prefix";
}

// The group a cluster derives is pinned byte for byte. A change to the GID's layout or to the FNV-1a of utils/fnv.h
// cannot then move a cluster to another group unnoticed. The expected bytes below are a recorded output of the
// derivation.
TEST(MulticastGroup, TheGroupOfAKnownClusterIsUnchanged) {
  const auto gid =
      backends::rdma::MulticastChannel::group_gid(list({{"10.0.0.1", 7777}, {"10.0.0.2", 7777}, {"10.0.0.3", 7778}}));
  const std::array<std::uint8_t, 16> expected = {0xff, 0x12, 0x60, 0x1b, 'c',  'o',  'm',  'm',
                                                 'p',  'a',  's',  's',  0xa0, 0xd7, 0xf3, 0x9b};
  std::array<std::uint8_t, 16> actual{};
  std::memcpy(actual.data(), gid.raw, 16);
  EXPECT_EQ(actual, expected) << fmt::format("the group's last four bytes are {:#04x} {:#04x} {:#04x} {:#04x}",
                                             actual[12], actual[13], actual[14], actual[15]);
}

// The group GID is the IPv6 destination of the RoCEv2 frames. A switch with
// MLD snooping forwards it only to the ports that reported a listener: the
// membership the channel holds from a socket, joined to this address.
TEST(MulticastGroup, TheGroupIsAnIpv6AddressTheSwitchCanLearn) {
  const auto gid =
      backends::rdma::MulticastChannel::group_gid(list({{"10.0.0.1", 7777}, {"10.0.0.2", 7777}, {"10.0.0.3", 7778}}));
  EXPECT_EQ(backends::rdma::MulticastChannel::group_address(gid), "ff12:601b:636f:6d6d:7061:7373:a0d7:f39b");
  const auto other = backends::rdma::MulticastChannel::group_gid(list({{"10.0.0.1", 13254}, {"10.0.0.2", 13254}}));
  EXPECT_TRUE(backends::rdma::MulticastChannel::group_address(other).starts_with("ff12:601b:636f:6d6d:7061:7373:"));
}
