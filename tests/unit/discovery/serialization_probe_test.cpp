#include "backends/registry.h"
#include "commpass.h"
#include "net/address/rdma_address.h"
#include "system/record.h"

#include <array>
#include <cstdint>
#include <gtest/gtest.h>
#include <string>
#include <unistd.h>

using namespace commpass;

// The local system, probed from a real interface, round-trips through the discovery record. The byte-order half of
// this test (a hand-built BinarySerializable) is in tests/unit/utils/serialization_test.cpp and the layout in
// tests/unit/discovery/record_test.cpp. This half runs a real init over lo (no root: a single node probes nothing).
TEST(SerializationProbe, LocalSystemRoundTripsThroughTheWire) {
  const std::string interface_name = "lo";
  Commpass commpass = Commpass::init(std::forward<const std::string>(interface_name));
  const system::LocalSystem &local_system = commpass.local_system();
  const std::vector<system::CapabilityHook> hooks =
      backends::Registry::builtin().capability_hooks(backends::BackendOptions{});
  const system::DiscoveryRecord record = system::DiscoveryRecord::of(local_system, net::Position{3}, hooks);
  std::array<std::uint8_t, system::DiscoveryRecord::SIZE> wire{};
  record.write(wire);
  const system::DiscoveryRecord back = system::DiscoveryRecord::read(wire);
  const system::RemoteSystem deserialized = back.to_remote(hooks);

  EXPECT_EQ(wire[0], net::OOB_VERSION);
  EXPECT_EQ(back.position, net::Position{3}) << "the position this node computed for itself rides along";
  EXPECT_EQ(back.role, local_system.role());
  EXPECT_EQ(back.port, local_system.port());
  EXPECT_EQ(local_system.port(), constants::DEFAULT_PORT) << "default Options must advertise DEFAULT_PORT";
  // A backend's bit is set in the record when this host supports the backend.
  const auto advertises = [&](std::uint8_t bit) {
    return (back.backends & bit) != 0;  // the bit, read out of the record's set
  };
  EXPECT_EQ(advertises(system::DiscoveryRecord::XDP_BIT), local_system.is_xdp_supported());
  EXPECT_EQ(advertises(system::DiscoveryRecord::AF_XDP_BIT), local_system.is_af_xdp_supported());
  // Every bit above the two kernel flags is clear.
  EXPECT_EQ(back.backends & ~0b11U, 0U)
      << "the backends byte carries the two kernel flags only: a kind's support is its blob and its probe";

  EXPECT_EQ(local_system.is_xdp_supported(), deserialized.is_xdp_supported());
  EXPECT_EQ(local_system.is_af_xdp_supported(), deserialized.is_af_xdp_supported());
  EXPECT_EQ(local_system.role(), deserialized.role());
  EXPECT_EQ(local_system.port(), deserialized.port());
  EXPECT_EQ(local_system.interface().name(), interface_name);
  EXPECT_EQ(local_system.interface().mac(), deserialized.interface().mac());
  EXPECT_EQ(local_system.interface().default_ip(), deserialized.interface().default_ip());
  EXPECT_EQ(local_system.interface().is_rdma_supported(), deserialized.interface().is_rdma_supported());
  EXPECT_EQ(local_system.interface().is_rdma_atomic_supported(), deserialized.interface().is_rdma_atomic_supported());
  EXPECT_EQ(local_system.interface().is_ethernet_active(), deserialized.interface().is_ethernet_active());
  EXPECT_EQ(local_system.interface().xdp_support(), deserialized.interface().xdp_support());
  EXPECT_EQ(local_system.interface().rdma_ports().size(), deserialized.interface().rdma_ports().size());
  EXPECT_FALSE(deserialized.interface().local());
  EXPECT_TRUE(local_system.interface().local());

  if (local_system.interface().is_rdma_supported()) {
    ASSERT_EQ(back.blobs.size(), 1U) << "the RDMA blob, and no other";
    EXPECT_EQ(back.blobs[0].kind, backends::Kind::RDMA.id);
    // The port image, the two flags and the four 16-bit numbers of the arena geometry. The loopback has no RDMA
    // port, so this branch runs only where the name above is changed to an interface with one.
    EXPECT_EQ(back.blobs[0].bytes.size(), net::RdmaPort::serialized_size + 2 + (4 * sizeof(std::uint16_t)));
    EXPECT_EQ(local_system.interface().default_rdma_port().lid(), deserialized.interface().default_rdma_port().lid());
    EXPECT_EQ(local_system.interface().default_rdma_port().port_index(),
              deserialized.interface().default_rdma_port().port_index());
  } else {
    // A node with AF_XDP advertises its queue set in a blob (nine bytes). lo has no RDMA port, so that is the one
    // blob. The remote built from the wire carries the set the hook recorded locally.
    if (local_system.is_af_xdp_supported()) {
      ASSERT_EQ(back.blobs.size(), 1U) << "AF_XDP's queue set alone: no RDMA on lo";
      EXPECT_EQ(back.blobs[0].kind, backends::Kind::AFXDP.id);
      EXPECT_EQ(back.blobs[0].bytes.size(), 9U);
      ASSERT_TRUE(local_system.afxdp_queues().has_value()) << "the hook records what it advertised";
      EXPECT_EQ(deserialized.afxdp_queues(), local_system.afxdp_queues()) << "the set back from the wire";
    } else {
      EXPECT_TRUE(back.blobs.empty()) << "no RDMA, no AF_XDP, no blob";
    }
    // The atomic flag is only ever set on the device that also contributed a
    // port, so a node with no RDMA cannot advertise atomics.
    EXPECT_FALSE(local_system.interface().is_rdma_atomic_supported());
  }
}
