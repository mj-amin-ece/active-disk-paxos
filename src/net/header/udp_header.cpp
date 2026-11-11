#include "net/header/udp_header.h"

#include <cstdint>
#include <cstring>

/*
 * The UDP header's setters (layer 2, net): the ports and the length in network order, the reset.
 */

namespace commpass::net {

UdpHeader &UdpHeader::set_source_port(std::uint16_t port) {
  m_header.source = htons(port);
  return *this;
}

UdpHeader &UdpHeader::set_dest_port(std::uint16_t port) {
  m_header.dest = htons(port);
  return *this;
}

UdpHeader &UdpHeader::set_len(std::uint16_t length) {
  m_header.len = htons(length);
  return *this;
}

UdpHeader &UdpHeader::reset() {
  std::memset(&m_header, 0, sizeof(m_header));
  return *this;
}
}  // namespace commpass::net
