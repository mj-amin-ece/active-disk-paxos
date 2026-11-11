#include "net/address/ip_address.h"
#include "net/address/rdma_address.h"
#include "system/nic/xdp_support.h"
#include "utils/serializable.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <unistd.h>

using namespace commpass;

// The discovery record's layout is pinned by tests/unit/discovery/record_test.cpp. This file keeps the byte-order
// contract of the builder and the parser the record is written with.
TEST(Serialization, EqualResults) {
  // The builder writes and the parser reads network byte order (big endian).
  static constexpr std::size_t PAYLOAD_SIZE = 14;

  class TestSerializable : public utils::BinarySerializable<PAYLOAD_SIZE> {
   public:
    std::uint16_t number = 0x0102;
    system::XdpSupport mode = system::XdpSupport::SKB;         // 0x00000002
    net::IpAddress first_ip = net::IpAddress("192.168.1.1");   // 0xC0A80101
    net::IpAddress second_ip = net::IpAddress("192.168.1.2");  // 0xC0A80102

    TestSerializable() = default;

    void serialize(std::span<std::uint8_t, PAYLOAD_SIZE> output) const {
      BinaryBuilder builder(output);
      builder.add(number);
      builder.add(mode);
      builder.add(first_ip.bytes());
      builder.add(second_ip.get_host_u32());
    }

    static TestSerializable deserialize(const std::span<std::uint8_t, PAYLOAD_SIZE> &&data) {
      auto parser = BinaryParser(data);
      TestSerializable sample;
      sample.number = parser.get<std::uint16_t>();
      sample.mode = parser.get<system::XdpSupport>();
      sample.first_ip = parser.get<net::IpAddress, net::IpAddress::size>();
      sample.second_ip = parser.get<net::IpAddress, net::IpAddress::size>();

      return sample;
    }
  };

  const auto sample = TestSerializable();
  std::array<std::uint8_t, PAYLOAD_SIZE> serialized{};
  const std::array<std::uint8_t, PAYLOAD_SIZE> expected{0x01, 0x02,               // number
                                                        0x00, 0x00, 0x00, 0x02,   // mode
                                                        0xC0, 0xA8, 0x01, 0x01,   // first_ip
                                                        0xC0, 0xA8, 0x01, 0x02};  // second_ip
  sample.serialize(serialized);
  EXPECT_EQ(serialized, expected);

  const auto decoded = TestSerializable::deserialize(serialized);
  EXPECT_EQ(decoded.number, 0x0102);
  EXPECT_EQ(decoded.mode, system::XdpSupport::SKB);
  EXPECT_EQ(decoded.first_ip.to_string(), "192.168.1.1");
  EXPECT_EQ(decoded.second_ip.to_string(), "192.168.1.2");
}

TEST(Serialization, TheHelpersAreConceptsNotBases) {
  static_assert(!std::is_polymorphic_v<commpass::net::RdmaPort>);
  static_assert(commpass::utils::Serializable<commpass::net::RdmaPort>);
}

TEST(RdmaPort, HoldsOneDefaultGid) {
  const commpass::net::GidAddress gid(std::string("fe80::1"));
  const commpass::net::RdmaPort port(1, gid, commpass::net::LidAddress{7}, 0);
  EXPECT_EQ(port.gid(), gid);
  EXPECT_EQ(port.port_index(), 1);
}
