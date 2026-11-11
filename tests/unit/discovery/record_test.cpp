#include "backends/backend.h"
#include "backends/registry.h"
#include "mem/arena_geometry.h"
#include "net/oob_header.h"
#include "peers.h"
#include "system/record.h"
#include "utils/error.h"

#include <array>
#include <cstdint>
#include <gtest/gtest.h>
#include <stdexcept>
#include <utility>
#include <vector>

using namespace commpass;

// The record carries the probed XDP support as 4 bytes: the values are the kernel's attach flags and must not drift
// when the type moves.
static_assert(static_cast<std::uint32_t>(system::XdpSupport::SKB) == 2U);
static_assert(static_cast<std::uint32_t>(system::XdpSupport::DRV) == 4U);
static_assert(static_cast<std::uint32_t>(system::XdpSupport::HW) == 8U);
static_assert(sizeof(system::XdpSupport) == 4);

namespace {
constexpr std::uint32_t RDMA_ID = backends::Kind::RDMA.id;

/** The four big-endian bytes of a blob's id. */
std::array<std::uint8_t, 4> id_bytes(std::uint32_t id) {
  return {static_cast<std::uint8_t>(id >> 24U), static_cast<std::uint8_t>(id >> 16U),
          static_cast<std::uint8_t>(id >> 8U), static_cast<std::uint8_t>(id)};
}

system::DiscoveryRecord sample() {
  system::DiscoveryRecord record{};
  record.version = net::OOB_VERSION;
  record.role = system::Role::CLIENT;
  record.port = 13300;
  record.position = net::Position{2};
  const std::array<std::uint8_t, 6> mac{0xde, 0xad, 0xbe, 0xef, 0x00, 0x01};
  record.mac = net::MacAddress(mac.data());
  record.ip = net::IpAddress("10.10.99.7");
  record.xdp_support = system::XdpSupport::SKB;
  record.backends = 0b11;  // XDP hooks and AF_XDP, no backend bits in the sample

  return record;
}
}  // namespace

// The record is a struct with a pinned size and no ifindex. The position the sender computed for itself rides
// along.
TEST(DiscoveryRecord, LayoutIsPinned) {
  // The blob area holds the RDMA port's image and geometry and the AF_XDP queue set.
  static_assert(system::DiscoveryRecord::SIZE == 85);
  static_assert(system::DiscoveryRecord::COMMON_SIZE == 21);
  static_assert(system::DiscoveryRecord::BLOB_AREA == 64);

  std::array<std::uint8_t, system::DiscoveryRecord::SIZE> wire{};
  sample().write(wire);
  const std::array<std::uint8_t, 21> common{7,    1,  0x33, 0xF4, 0x00, 0x02, 0xde, 0xad, 0xbe, 0xef, 0x00,
                                            0x01, 10, 10,   99,   7,    0,    0,    0,    2,    0b11};
  for (std::size_t i = 0; i < common.size(); ++i) {
    EXPECT_EQ(wire[i], common[i]) << "byte " << i;
  }
  EXPECT_EQ(wire[21], 0) << "no blob: the area starts with a count of zero";

  const auto back = system::DiscoveryRecord::read(wire);
  EXPECT_EQ(back.role, system::Role::CLIENT);
  EXPECT_EQ(back.port, 13300);
  EXPECT_EQ(back.position, net::Position{2});
  EXPECT_EQ(back.mac.to_string(), "de:ad:be:ef:0:1");
  EXPECT_EQ(back.ip.to_string(), "10.10.99.7");
  EXPECT_EQ(back.xdp_support, system::XdpSupport::SKB);
  EXPECT_EQ(back.backends, 0b11);
  EXPECT_TRUE(back.blobs.empty());
}

// The exact bytes of a record with two capability blobs: what the wire helpers (net/wire.h) the record goes through
// must keep writing and reading, byte for byte.
TEST(DiscoveryRecord, TwoBlobsLayoutIsPinnedByteForByte) {
  auto record = sample();
  record.blobs.push_back({.kind = RDMA_ID, .bytes = {0x01, 0x02, 0x03}});
  record.blobs.push_back({.kind = backends::Kind::AFXDP.id, .bytes = {0xAA, 0xBB}});
  std::array<std::uint8_t, system::DiscoveryRecord::SIZE> wire{};
  record.write(wire);

  std::array<std::uint8_t, system::DiscoveryRecord::SIZE> expected{
      7, 1, 0x33, 0xF4, 0x00, 0x02, 0xde, 0xad, 0xbe, 0xef, 0x00, 0x01, 10, 10, 99, 7, 0, 0, 0, 2, 0b11, 2};
  std::size_t offset = 22;
  for (const std::uint8_t byte : id_bytes(RDMA_ID)) {
    expected[offset++] = byte;
  }
  expected[offset++] = 3;
  for (const std::uint8_t byte : {0x01, 0x02, 0x03}) {
    expected[offset++] = static_cast<std::uint8_t>(byte);
  }
  for (const std::uint8_t byte : id_bytes(backends::Kind::AFXDP.id)) {
    expected[offset++] = byte;
  }
  expected[offset++] = 2;
  expected[offset++] = 0xAA;
  expected[offset++] = 0xBB;

  EXPECT_EQ(offset, 37U);
  EXPECT_EQ(wire, expected);

  const auto back = system::DiscoveryRecord::read(wire);
  ASSERT_EQ(back.blobs.size(), 2U);
  EXPECT_EQ(back.blobs[0].kind, RDMA_ID);
  EXPECT_EQ(back.blobs[0].bytes, (std::vector<std::uint8_t>{0x01, 0x02, 0x03}));
  EXPECT_EQ(back.blobs[1].kind, backends::Kind::AFXDP.id);
  EXPECT_EQ(back.blobs[1].bytes, (std::vector<std::uint8_t>{0xAA, 0xBB}));
}

TEST(DiscoveryRecord, BlobsRoundTripAndAreBounded) {
  auto record = sample();
  record.blobs.push_back({.kind = RDMA_ID, .bytes = std::vector<std::uint8_t>(22, 0xAB)});
  std::array<std::uint8_t, system::DiscoveryRecord::SIZE> wire{};
  record.write(wire);

  EXPECT_EQ(wire[21], 1) << "one blob";
  const std::array<std::uint8_t, 4> id = id_bytes(RDMA_ID);
  for (std::size_t i = 0; i < 4; ++i) {
    EXPECT_EQ(wire[22 + i], id[i]) << "id byte " << i << " (big-endian)";
  }
  EXPECT_EQ(wire[26], 22);
  EXPECT_EQ(wire[27], 0xAB);
  EXPECT_EQ(wire[48], 0xAB) << "the last byte of the blob";
  EXPECT_EQ(wire[49], 0) << "the rest of the area is zero";

  const auto back = system::DiscoveryRecord::read(wire);
  ASSERT_EQ(back.blobs.size(), 1U);
  EXPECT_EQ(back.blobs[0].kind, RDMA_ID);
  EXPECT_EQ(back.blobs[0].bytes, std::vector<std::uint8_t>(22, 0xAB));

  record.blobs.push_back({.kind = backends::Kind::AFXDP.id,
                          .bytes = std::vector<std::uint8_t>(40, 1)});  // 1 + 5 + 22 + 5 + 40 > 64 (the blob area)
  EXPECT_THROW(record.write(wire), commpass::ConfigError);
}

// A blob of a backend this program did not register (a peer built with a plug-in) is carried as opaque bytes and
// skipped by the hooks. Nothing throws and nothing of the remote is touched by it.
TEST(DiscoveryRecord, ABlobOfAnUnregisteredKindIsSkipped) {
  auto record = sample();
  record.blobs.push_back({.kind = backends::Kind("GHOST").id, .bytes = std::vector<std::uint8_t>{1, 2, 3}});
  std::array<std::uint8_t, system::DiscoveryRecord::SIZE> wire{};
  record.write(wire);

  const auto back = system::DiscoveryRecord::read(wire);
  ASSERT_EQ(back.blobs.size(), 1U);
  EXPECT_EQ(back.blobs[0].kind, backends::Kind("GHOST").id);
  EXPECT_EQ(back.blobs[0].bytes, (std::vector<std::uint8_t>{1, 2, 3}));

  system::RemoteSystem remote =
      back.to_remote(backends::Registry::builtin().capability_hooks(backends::BackendOptions{}));
  EXPECT_FALSE(remote.interface().is_rdma_supported());
  EXPECT_EQ(remote.port(), 13300);

  // The kind the blob names is nothing this program registered. `usable` throws `ConfigError`, since the table
  // knows no entry, and the automatic choice never picks it.
  const system::RemoteSystem local = test_support::make_remote({.name = "me", .ip = "10.10.99.1"});
  std::vector<system::RemoteSystem> remotes;
  remotes.push_back(std::move(remote));
  EXPECT_THROW((void) backends::Registry::builtin().usable(backends::Kind("GHOST"), local, remotes),
               commpass::ConfigError);
  EXPECT_NE(backends::Registry::builtin().choose(local, remotes, std::nullopt), backends::Kind("GHOST"));
}

TEST(DiscoveryRecord, AnotherVersionIsRefused) {
  std::array<std::uint8_t, system::DiscoveryRecord::SIZE> wire{};
  sample().write(wire);
  wire[0] = 5;  // the version before the 32-bit ids
  EXPECT_THROW((void) system::DiscoveryRecord::read(wire), commpass::ConfigError);
}

// A blob whose length runs past the area makes the record malformed: `read` throws `ConfigError` (`peer-record`).
// A garbage role is clamped to MEMBER and a zero port to the default port.
TEST(DiscoveryRecord, AMalformedBlobIsRefusedAndTheScalarsAreClamped) {
  std::array<std::uint8_t, system::DiscoveryRecord::SIZE> wire{};
  sample().write(wire);
  wire[21] = 1;
  const std::array<std::uint8_t, 4> id = id_bytes(RDMA_ID);
  for (std::size_t i = 0; i < 4; ++i) {
    wire[22 + i] = id[i];
  }
  wire[26] = 60;  // 27 + 60 > 85
  EXPECT_THROW((void) system::DiscoveryRecord::read(wire), commpass::ConfigError);

  sample().write(wire);
  // Two blobs announced. The first fills the area (22 + 5 + 55 = 82), so the second's header runs past 85.
  wire[21] = 2;
  wire[26] = 55;
  EXPECT_THROW((void) system::DiscoveryRecord::read(wire), commpass::ConfigError);

  sample().write(wire);
  wire[1] = 7;  // no such role
  wire[2] = 0;  // port 0
  wire[3] = 0;
  const auto back = system::DiscoveryRecord::read(wire);
  EXPECT_EQ(back.role, system::Role::MEMBER);
  EXPECT_EQ(back.port, constants::DEFAULT_PORT);
}

// The remote built from a record: the interface is a remote one (no index, no name), the two flags and the role and
// port are the record's.
TEST(DiscoveryRecord, ToRemoteBuildsTheRemoteSystem) {
  const system::RemoteSystem remote = sample().to_remote({});
  EXPECT_EQ(remote.role(), system::Role::CLIENT);
  EXPECT_EQ(remote.port(), 13300);
  EXPECT_TRUE(remote.is_xdp_supported());
  EXPECT_TRUE(remote.is_af_xdp_supported());

  EXPECT_EQ(remote.interface().default_ip().to_string(), "10.10.99.7");
  EXPECT_EQ(remote.interface().mac().to_string(), "de:ad:be:ef:0:1");
  EXPECT_EQ(remote.interface().xdp_support(), system::XdpSupport::SKB);
  EXPECT_FALSE(remote.interface().local());
  EXPECT_FALSE(remote.interface().is_rdma_supported());
  EXPECT_FALSE(remote.interface().is_rdma_atomic_supported());
}

TEST(DiscoveryRecord, TheRdmaBlobCarriesThePortAtomicsTheLinkLayerAndTheGeometry) {
  // The RDMA entry's hooks, driven directly: a port image, the two flags and the arena geometry (four big-endian
  // 16-bit numbers, the defaults 1500 / 4096 / 2048 / 16).
  const backends::Entry &rdma = backends::Registry::builtin().entry(backends::Kind::RDMA);
  ASSERT_NE(rdma.parse_capabilities, nullptr);
  ASSERT_NE(rdma.capabilities, nullptr);

  const std::array<std::uint8_t, 30> blob{0x01, 0x00, 0x32, 0x01, 0xfe, 0x80, 0,    0,    0,    0,
                                          0,    0,    0xf4, 0x52, 0x14, 0x03, 0x00, 0x15, 0x6d, 0x51,
                                          1,    1,    0x05, 0xDC, 0x10, 0x00, 0x08, 0x00, 0x00, 0x10};

  system::RemoteSystem remote = test_support::make_remote({.name = "r", .ip = "10.0.0.1"});
  EXPECT_FALSE(remote.arena_geometry().has_value()) << "no blob, no geometry";
  rdma.parse_capabilities(remote, blob);
  EXPECT_TRUE(remote.interface().is_rdma_supported());
  EXPECT_EQ(remote.interface().default_rdma_port().port_index(), 1);
  EXPECT_EQ(remote.interface().default_rdma_port().lid(), 0x0032);
  EXPECT_TRUE(remote.interface().is_rdma_atomic_supported());
  EXPECT_TRUE(remote.interface().is_ethernet_active());
  ASSERT_TRUE(remote.arena_geometry().has_value());
  EXPECT_EQ(*remote.arena_geometry(), mem::ArenaGeometry{});

  // A second blob with another geometry replaces the first.
  std::array<std::uint8_t, 30> large = blob;
  large[22] = 0x10;  // slot_bytes 4096
  large[23] = 0x00;
  large[29] = 0x20;  // landing_slots 32
  rdma.parse_capabilities(remote, large);
  EXPECT_EQ(remote.arena_geometry()->slot_bytes, 4096U);
  EXPECT_EQ(remote.arena_geometry()->landing_slots, 32U);

  // The same blob through the record: the hook is found by the backend's kind.
  auto record = sample();
  record.blobs.push_back({.kind = RDMA_ID, .bytes = std::vector<std::uint8_t>(blob.begin(), blob.end())});
  const system::RemoteSystem through =
      record.to_remote(backends::Registry::builtin().capability_hooks(backends::BackendOptions{}));
  EXPECT_TRUE(through.interface().is_rdma_supported());
  EXPECT_EQ(through.interface().default_rdma_port().lid(), 0x0032);

  // The hook throws `ConfigError` on a blob of the wrong size.
  const std::array<std::uint8_t, 5> wrong{};
  EXPECT_THROW(rdma.parse_capabilities(remote, wrong), commpass::ConfigError);

  // The UDP entry carries no blob; AF_XDP's is its queue set (below).
  EXPECT_EQ(backends::Registry::builtin().entry(backends::Kind::UDP).capabilities, nullptr);
  EXPECT_NE(backends::Registry::builtin().entry(backends::Kind::AFXDP).parse_capabilities, nullptr);
}

// The AF_XDP blob carries the instance's queue set: a flag byte (bit 0: steered) and the 64-bit mask, big-endian,
// nine bytes. Every node decides the two-instance rule from the records.
TEST(DiscoveryRecord, TheAfxdpBlobCarriesTheQueueSet) {
  const backends::Entry &afxdp = backends::Registry::builtin().entry(backends::Kind::AFXDP);
  ASSERT_NE(afxdp.parse_capabilities, nullptr);
  ASSERT_NE(afxdp.capabilities, nullptr);

  const std::array<std::uint8_t, 9> blob{1, 0, 0, 0, 0, 0, 0, 0, 0b1010};
  system::RemoteSystem remote = test_support::make_remote({.name = "r", .ip = "10.0.0.1"});
  EXPECT_FALSE(remote.afxdp_queues().has_value()) << "no blob, no set";
  afxdp.parse_capabilities(remote, blob);
  ASSERT_TRUE(remote.afxdp_queues().has_value());
  EXPECT_EQ(remote.afxdp_queues()->first, 0b1010U);
  EXPECT_TRUE(remote.afxdp_queues()->second);

  const std::array<std::uint8_t, 9> unsteered{0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF};
  afxdp.parse_capabilities(remote, unsteered);
  EXPECT_EQ(remote.afxdp_queues()->first, 0xFFFFU);
  EXPECT_FALSE(remote.afxdp_queues()->second);

  // Through the record: the hook is found by the kind.
  auto record = sample();
  record.blobs.push_back(
      {.kind = backends::Kind::AFXDP.id, .bytes = std::vector<std::uint8_t>(blob.begin(), blob.end())});
  const system::RemoteSystem through =
      record.to_remote(backends::Registry::builtin().capability_hooks(backends::BackendOptions{}));
  ASSERT_TRUE(through.afxdp_queues().has_value());
  EXPECT_EQ(through.afxdp_queues()->first, 0b1010U);

  const std::array<std::uint8_t, 4> wrong{};
  EXPECT_THROW(afxdp.parse_capabilities(remote, wrong), commpass::ConfigError);
}
