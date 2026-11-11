#include "net/header/ethernet_header.h"
#include "net/header/ip_header.h"
#include "net/header/udp_header.h"

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <type_traits>

using namespace commpass::net;

// The textbook IPv4 header (RFC 1071 arithmetic) has checksum b1 e6. Its bytes: 45 00 00 3c 1c 46 40 00 40 06
// 00 00 ac 10 0a 63 ac 10 0a 0c.
TEST(IpHeaderTest, ChecksumMatchesAKnownVector) {
  struct iphdr raw{};
  raw.version = 4;
  raw.ihl = 5;
  raw.tos = 0;
  raw.tot_len = htons(0x003c);
  raw.id = htons(0x1c46);
  raw.frag_off = htons(0x4000);
  raw.ttl = 64;
  raw.protocol = 6;
  raw.check = 0;
  inet_pton(AF_INET, "172.16.10.99", &raw.saddr);
  inet_pton(AF_INET, "172.16.10.12", &raw.daddr);

  IpHeader header(raw);
  header.checksum();
  EXPECT_EQ(header.get().check, htons(0xb1e6));
}

TEST(IpHeaderTest, ChecksumIsRecomputedNotAccumulated) {
  struct iphdr raw{};
  raw.version = 4;
  raw.ihl = 5;
  raw.ttl = 64;
  raw.protocol = 17;
  raw.tot_len = htons(28);
  inet_pton(AF_INET, "10.10.0.10", &raw.saddr);
  inet_pton(AF_INET, "10.10.0.11", &raw.daddr);

  IpHeader header(raw);
  header.checksum();
  const auto once = header.get().check;
  header.checksum();
  EXPECT_EQ(header.get().check, once);
  EXPECT_NE(once, 0);
}

// The special members of the header wrappers are the defaults.
TEST(IpHeaderTest, TheHeaderWrappersAreTriviallyCopyConstructible) {
  static_assert(std::is_trivially_copy_constructible_v<IpHeader>);
  static_assert(std::is_trivially_copy_constructible_v<EthernetHeader>);
  static_assert(std::is_trivially_copy_constructible_v<UdpHeader>);
}
