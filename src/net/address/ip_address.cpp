#include "net/address/ip_address.h"

#include "utils/error.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cstdint>
#include <cstring>
#include <netinet/in.h>

/*
 * The IPv4 address's conversions (layer 2, net): dotted text in and out through the C library, the 32-bit forms.
 */

namespace commpass::net {

const IpAddress IpAddress::ANY = IpAddress::from_network_u32(INADDR_ANY);
const IpAddress IpAddress::BROADCAST = IpAddress::from_network_u32(INADDR_BROADCAST);

IpAddress::IpAddress() = default;

IpAddress::IpAddress(std::span<const std::uint8_t, size> bytes) : Address(bytes) {}

IpAddress::IpAddress(const std::uint8_t *bytes) : Address(bytes) {}

IpAddress::IpAddress(const std::string &text) {
  struct in_addr parsed{};
  if (inet_aton(text.c_str(), &parsed) == 0) {
    throw ConfigError(ErrorCode::INVALID_ADDRESS, "Invalid IP address");
  }
  const auto *bytes = reinterpret_cast<const std::uint8_t *>(&parsed.s_addr);
  std::copy(bytes, bytes + size, m_bytes.begin());
}

namespace {
constexpr std::uint8_t CLASS_D_MASK = 0xF0;    // the first byte's top four bits
constexpr std::uint8_t CLASS_D_PREFIX = 0xE0;  // 1110: 224.0.0.0/4
}  // namespace

bool IpAddress::is_multicast() const noexcept {
  return (m_bytes[0] & CLASS_D_MASK) == CLASS_D_PREFIX;
}

std::string IpAddress::to_string() const noexcept {
  // `inet_ntop` into a local buffer: `inet_ntoa` formats into a static one that POSIX does not promise to be
  // per-thread, though the one of glibc is.
  char text[INET_ADDRSTRLEN]{};
  if (inet_ntop(AF_INET, m_bytes.data(), text, sizeof text) == nullptr) {
    return "<invalid>";
  }
  return text;
}

IpAddress IpAddress::from_network_u32(std::uint32_t address) {
  static_assert(sizeof(std::uint32_t) == size, "an IPv4 address is a 32-bit integer");
  return IpAddress(reinterpret_cast<const std::uint8_t *>(&address));
}

IpAddress IpAddress::from_host_u32(std::uint32_t address) {
  return IpAddress::from_network_u32(htonl(address));
}

std::uint32_t IpAddress::get_network_u32() const noexcept {
  std::uint32_t address = 0;
  // The four bytes need no alignment: an address lives inside records and frames.
  std::memcpy(&address, m_bytes.data(), sizeof(address));
  return address;
}

std::uint32_t IpAddress::get_host_u32() const noexcept {
  return ntohl(get_network_u32());
}

}  // namespace commpass::net
