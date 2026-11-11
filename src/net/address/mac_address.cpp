#include "net/address/mac_address.h"

#include "utils/error.h"

#include <algorithm>
#include <cstdint>
#include <net/ethernet.h>
#include <netinet/ether.h>

/*
 * The Ethernet address's conversions (layer 2, net): colon-separated hex in and out through the C library.
 */

namespace commpass::net {

const MacAddress MacAddress::BROADCAST = MacAddress({0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF});

MacAddress::MacAddress() = default;

MacAddress::MacAddress(std::span<const std::uint8_t, size> bytes) : Address<size>(bytes) {}

MacAddress::MacAddress(const std::uint8_t *bytes) : Address<size>(bytes) {}

MacAddress::MacAddress(std::initializer_list<std::uint8_t> bytes) {
  if (bytes.size() != size) {
    throw ConfigError(ErrorCode::INVALID_ADDRESS, "Invalid Ethernet address");
  }
  std::ranges::copy(bytes, m_bytes.begin());
}

MacAddress::MacAddress(const std::string &text) {
  struct ether_addr *parsed = ether_aton(text.c_str());
  if (parsed == nullptr) {
    throw ConfigError(ErrorCode::INVALID_ADDRESS, "Invalid Ethernet address");
  }
  std::copy(parsed->ether_addr_octet, parsed->ether_addr_octet + size, m_bytes.begin());
}

std::string MacAddress::to_string() const noexcept {
  struct ether_addr address{};
  std::ranges::copy(m_bytes, address.ether_addr_octet);
  return ether_ntoa(&address);
}

}  // namespace commpass::net
