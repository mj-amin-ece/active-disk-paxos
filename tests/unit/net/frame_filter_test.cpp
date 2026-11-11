#include "net/frame_filter.h"
#include "net/header/frame_header.h"
#include "net/oob_header.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>

using namespace commpass;
using namespace commpass::net;

namespace {
std::array<std::uint8_t, 64> datagram(OobPhase phase, std::uint16_t version = OOB_VERSION,
                                      std::uint32_t magic = OOB_MAGIC) {
  std::array<std::uint8_t, 64> out{};
  OobHeader header{};
  header.magic = magic;
  header.version = version;
  header.phase = static_cast<std::uint8_t>(phase);
  header.flag = 0;
  std::memcpy(out.data(), &header, OOB_HEADER_SIZE);
  return out;
}
}  // namespace

// A bootstrap datagram (a late discovery hello, an exchange retransmit) that reaches a data-plane socket after init
// must be dropped by every backend. It is never handed to the routines as a payload.
TEST(BootstrapStraggler, RecognisesOurDiscoveryAndExchangeDatagrams) {
  const auto discovery = datagram(OobPhase::DISCOVERY);
  const auto exchange = datagram(OobPhase::EXCHANGE);
  EXPECT_TRUE(is_bootstrap_straggler(discovery.data(), discovery.size()));
  EXPECT_TRUE(is_bootstrap_straggler(exchange.data(), exchange.size()));
}

TEST(BootstrapStraggler, APayloadWithoutOurMagicIsNotOne) {
  std::array<std::uint8_t, 64> payload{};
  for (std::size_t i = 0; i < payload.size(); ++i) {
    // Bytes that carry no magic: seven times the index, truncated to a byte.
    payload[i] = static_cast<std::uint8_t>(i * 7);
  }
  EXPECT_FALSE(is_bootstrap_straggler(payload.data(), payload.size()));

  const auto wrong_version = datagram(OobPhase::DISCOVERY, static_cast<std::uint16_t>(OOB_VERSION + 1));
  EXPECT_FALSE(is_bootstrap_straggler(wrong_version.data(), wrong_version.size()));
}

TEST(BootstrapStraggler, AShortPayloadIsNotOne) {
  const auto discovery = datagram(OobPhase::DISCOVERY);
  EXPECT_FALSE(is_bootstrap_straggler(discovery.data(), OOB_HEADER_SIZE - 1));  // too short to carry a header
  EXPECT_FALSE(is_bootstrap_straggler(discovery.data(), 0));
}

// The data plane's rule: the first byte tells a frame (0xC5) from a bootstrap straggler from anything else. The
// straggler's first byte is the OOB magic in native order: 0x50 on a little-endian host. A frame whose header
// claims more bytes than arrived, or a sender outside the cluster, is dropped before any table is indexed.
TEST(FrameFilter, ClassifiesByTheFirstByte) {
  std::array<std::uint8_t, 64> frame{};
  FrameHeader header;
  header.set_tag(1).set_sender(Position{0}).set_length(56);
  std::memcpy(frame.data(), &header, 8);
  EXPECT_EQ(classify(frame.data(), frame.size(), 4), FrameKind::FRAME);

  const auto straggler = datagram(OobPhase::DISCOVERY);
  EXPECT_EQ(classify(straggler.data(), straggler.size(), 4), FrameKind::STRAGGLER);

  std::array<std::uint8_t, 64> noise{};
  noise[0] = 0x42;
  EXPECT_EQ(classify(noise.data(), noise.size(), 4), FrameKind::FOREIGN);
}

TEST(FrameFilter, ALengthBeyondTheBytesIsDropped) {
  std::array<std::uint8_t, 32> frame{};
  FrameHeader header;
  header.set_tag(1).set_sender(Position{0}).set_length(100);  // 100 > 24 available
  std::memcpy(frame.data(), &header, 8);
  EXPECT_EQ(classify(frame.data(), frame.size(), 4), FrameKind::FOREIGN);

  header.set_length(24);
  std::memcpy(frame.data(), &header, 8);
  EXPECT_EQ(classify(frame.data(), frame.size(), 4), FrameKind::FRAME);
}

TEST(FrameFilter, ASenderOutsideTheClusterIsDropped) {
  std::array<std::uint8_t, 16> frame{};
  FrameHeader header;
  header.set_tag(1).set_sender(Position{4}).set_length(8);  // the cluster has 4 positions: 0..3
  std::memcpy(frame.data(), &header, 8);
  EXPECT_EQ(classify(frame.data(), frame.size(), 4), FrameKind::FOREIGN);
  EXPECT_EQ(classify(frame.data(), 7, 4), FrameKind::FOREIGN) << "shorter than a header";
}
