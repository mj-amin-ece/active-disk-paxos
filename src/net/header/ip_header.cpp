#include "net/header/ip_header.h"

#include <cstdint>
#include <cstring>

/*
 * The IPv4 header's setters (layer 2, net): the defaults of a fresh header, the addresses, the protocol, the
 * length, and the checksum over the header as it stands.
 */

namespace commpass::net {

IpHeader &IpHeader::reset() {
  std::memset(&m_header, 0, sizeof(m_header));
  m_header.ihl = IHL_WITHOUT_OPTIONS;
  m_header.version = IPV4;
  m_header.ttl = DEFAULT_TTL;
  return *this;
}

IpHeader &IpHeader::set_from(const IpAddress &address) {
  m_header.saddr = address.get_network_u32();
  return *this;
}

IpHeader &IpHeader::set_to(const IpAddress &address) {
  m_header.daddr = address.get_network_u32();
  return *this;
}

IpHeader &IpHeader::set_protocol(std::uint8_t protocol) {
  m_header.protocol = protocol;
  return *this;
}

IpHeader &IpHeader::set_total_length(std::uint16_t length) {
  m_header.tot_len = htons(length);
  return *this;
}

IpHeader &IpHeader::checksum() {
  // Computed over the header with the field zeroed, as the receiver does. A NIC with tx-checksum-ipv4 would
  // overwrite it; a strict receiver (a router, a kernel with checksum validation) drops a frame without it.
  m_header.check = 0;
  m_header.check = ip_fast_csum(reinterpret_cast<const std::uint8_t *>(&m_header), m_header.ihl);
  return *this;
}
}  // namespace commpass::net
