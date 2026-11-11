#include "net/header/frame_header.h"

#include <array>
#include <cstring>
#include <gtest/gtest.h>

using namespace commpass;

// Eight bytes, network byte order, in front of every payload.
TEST(FrameHeader, LayoutIsPinned) {
  static_assert(sizeof(net::FrameHeader) == 8);
  static_assert(net::FrameHeader::size == 8);

  net::FrameHeader header;
  header.set_tag(0x1234).set_sender(net::Position{7}).set_length(64);
  std::array<std::uint8_t, 8> bytes{};
  std::memcpy(bytes.data(), &header, 8);
  const std::array<std::uint8_t, 8> expected{0xC5, 0x01, 0x12, 0x34, 0x00, 0x07, 0x00, 0x40};
  EXPECT_EQ(bytes, expected);

  EXPECT_EQ(header.tag(), 0x1234);
  EXPECT_EQ(header.sender(), net::Position{7});
  EXPECT_EQ(header.length(), 64U);
  EXPECT_TRUE(header.valid());
}

TEST(FrameHeader, AWrongMagicOrVersionIsInvalid) {
  net::FrameHeader header;
  header.magic = 0x50;
  EXPECT_FALSE(header.valid());

  header = net::FrameHeader{};
  header.version = 2;
  EXPECT_FALSE(header.valid());
}
