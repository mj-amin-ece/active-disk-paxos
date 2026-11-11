#include "net/wire.h"

#include <array>
#include <cstdint>
#include <gtest/gtest.h>

using namespace commpass::net;

// The big-endian helpers: the byte order the discovery record and the backends' blobs are written in.
TEST(Wire, PutWritesMostSignificantByteFirst) {
  std::array<std::uint8_t, 8> bytes{};
  wire::put_u32(bytes, 0, 0x01020304U);
  EXPECT_EQ(bytes, (std::array<std::uint8_t, 8>{0x01, 0x02, 0x03, 0x04, 0, 0, 0, 0}));

  wire::put_u16(bytes, 4, 0xABCDU);
  EXPECT_EQ(bytes[4], 0xAB);
  EXPECT_EQ(bytes[5], 0xCD);
  EXPECT_EQ(bytes[6], 0) << "the bytes past the value are untouched";
}

TEST(Wire, GetReadsMostSignificantByteFirst) {
  const std::array<std::uint8_t, 6> bytes{0xAB, 0xCD, 0x00, 0x00, 0x00, 0x2A};
  EXPECT_EQ(wire::get_u16(bytes, 0), 0xABCDU);
  EXPECT_EQ(wire::get_u32(bytes, 2), 42U);
}

TEST(Wire, AU64RoundTripsAtAnOffset) {
  std::array<std::uint8_t, 12> bytes{};
  wire::put_u64(bytes, 3, 0x0102030405060708ULL);
  EXPECT_EQ(bytes[3], 0x01);
  EXPECT_EQ(bytes[10], 0x08);
  EXPECT_EQ(wire::get_u64(bytes, 3), 0x0102030405060708ULL);
}

TEST(Wire, TheHelpersAreConstantExpressions) {
  constexpr std::array<std::uint8_t, 2> bytes{0x12, 0x34};
  static_assert(wire::get_u16(bytes, 0) == 0x1234U);
}
