#include "net/header/ethernet_header.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

/*
 * The Ethernet header's setters (layer 2, net): the two addresses copied in, the EtherType in network order.
 */

namespace commpass::net {

EthernetHeader &EthernetHeader::reset() {
  std::memset(&m_header, 0, sizeof(m_header));
  return *this;
}

EthernetHeader &EthernetHeader::set_from(const MacAddress &mac) {
  std::ranges::copy(mac.bytes(), m_header.h_source);
  return *this;
}

EthernetHeader &EthernetHeader::set_to(const MacAddress &mac) {
  std::ranges::copy(mac.bytes(), m_header.h_dest);
  return *this;
}

EthernetHeader &EthernetHeader::set_type(std::uint16_t type) {
  m_header.h_proto = htons(type);
  return *this;
}
}  // namespace commpass::net
