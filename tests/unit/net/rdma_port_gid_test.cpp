// A record may advertise an RDMA port without a GID (its flag byte 0). The library's own discovery never does, but
// a foreign record could. A caller that reads the GID must get `EnvironmentError` (`no-rdma-port`), not undefined
// behaviour.
#include "net/address/rdma_address.h"
#include "system/nic/network_interface.h"
#include "utils/error.h"

#include <array>
#include <cstdint>
#include <gtest/gtest.h>
#include <span>

using namespace commpass;

TEST(RdmaPort, APortWithoutAGidIsRefusedByCodeWhereItsGidIsRead) {
  std::array<std::uint8_t, net::RdmaPort::serialized_size> bytes{};
  bytes[0] = 1;  // port 1, LID 0, the GID flag 0: no GID
  const net::RdmaPort port = net::RdmaPort::deserialize(std::span<std::uint8_t, net::RdmaPort::serialized_size>(bytes));
  EXPECT_FALSE(port.gid().has_value());

  system::NetworkInterface remote = system::NetworkInterface::remote(
      net::MacAddress(), net::IpAddress(std::string("10.0.0.1")), system::XdpSupport::NONE);
  remote.add_rdma_port(port);
  EXPECT_TRUE(remote.is_rdma_supported());

  try {
    (void) remote.default_gid();
    FAIL() << "a port without a GID";
  } catch (const EnvironmentError &e) {
    EXPECT_EQ(e.code(), ErrorCode::NO_RDMA_PORT);
  }
}
