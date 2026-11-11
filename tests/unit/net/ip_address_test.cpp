#include "commpass.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <gtest/gtest.h>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_set>
#include <vector>

using namespace commpass;

TEST(IpAddress, EqualResults) {
  const net::IpAddress from_text = net::IpAddress("192.168.1.1");
  const net::IpAddress from_decimal = net::IpAddress::from_host_u32(3232235777);
  const net::IpAddress from_hex = net::IpAddress::from_host_u32(0xC0A80101);
  std::array<std::uint8_t, 4> address{192, 168, 1, 1};
  const net::IpAddress from_bytes = net::IpAddress(address);

  EXPECT_EQ(from_text.to_string(), "192.168.1.1");
  EXPECT_EQ(from_decimal.to_string(), "192.168.1.1");
  EXPECT_EQ(from_hex.to_string(), "192.168.1.1");
  EXPECT_EQ(from_bytes.to_string(), "192.168.1.1");
}

// `to_string` formats through inet_ntop into a buffer of its own call. The other formatter, inet_ntoa, writes into
// one static buffer. POSIX does not promise that buffer to be per thread, so two threads formatting at once could
// read each other's text.
TEST(IpAddress, ToStringIsThreadSafe) {
  const std::array<net::IpAddress, 4> addresses{net::IpAddress("10.0.0.1"), net::IpAddress("192.168.7.77"),
                                                net::IpAddress("172.16.254.3"), net::IpAddress("8.8.4.4")};
  const std::array<std::string, 4> expected{"10.0.0.1", "192.168.7.77", "172.16.254.3", "8.8.4.4"};
  std::atomic<int> wrong{0};

  // Four threads format one address each at the same time. The block's end joins them.
  {
    std::vector<std::jthread> threads;
    threads.reserve(addresses.size());
    for (std::size_t slot = 0; slot < addresses.size(); ++slot) {
      threads.emplace_back([&, slot] {
        for (int i = 0; i < 20000; ++i) {
          if (addresses[slot].to_string() != expected[slot]) {
            ++wrong;
          }
        }
      });
    }
  }
  EXPECT_EQ(wrong.load(), 0);
}

// An address is a plain value: its bytes, no vtable. It is hashed and compared by them.
TEST(IpAddress, IsAPlainFourByteValue) {
  static_assert(sizeof(net::IpAddress) == 4);
  static_assert(!std::is_polymorphic_v<net::IpAddress>);
}

TEST(IpAddress, HashesAndComparesByItsBytes) {
  const std::unordered_set<net::IpAddress> set{net::IpAddress("10.0.0.1")};
  EXPECT_TRUE(set.contains(net::IpAddress("10.0.0.1")));
  EXPECT_NE(net::IpAddress("10.0.0.1"), net::IpAddress("10.0.0.2"));
}

// The UDP multicast group must be a class D address, 224.0.0.0/4.
TEST(IpAddress, IsMulticastIsTheClassDRange) {
  EXPECT_TRUE(net::IpAddress("224.0.0.1").is_multicast());
  EXPECT_TRUE(net::IpAddress("239.255.255.255").is_multicast());
  EXPECT_FALSE(net::IpAddress("223.255.255.255").is_multicast());
  EXPECT_FALSE(net::IpAddress("240.0.0.0").is_multicast());
  EXPECT_FALSE(net::IpAddress::BROADCAST.is_multicast());
  EXPECT_FALSE(net::IpAddress("10.0.0.1").is_multicast());
}
