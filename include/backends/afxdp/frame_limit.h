#pragma once

#include "net/header/ethernet_header.h"
#include "net/header/frame_header.h"
#include "net/header/ip_header.h"
#include "net/header/udp_header.h"

#include <algorithm>
#include <cstddef>

/*
 * The AF_XDP frame's payload ceiling (layer 7, backends): what one UMEM frame carries to the wire under the
 * interface's MTU, less the headers the frame carries. The backend computes it once at construction, and
 * `create_packet` throws `ConfigError` (`payload-too-large`) for a larger payload.
 */

namespace commpass::backends::afxdp {

/**
 * The largest payload one frame carries to the wire. The IP packet's ceiling is the interface MTU, or the UMEM frame
 * less the Ethernet header when that is smaller. The payload is that ceiling minus the IP and UDP headers and the
 * eight-byte frame header, which is payload from IP's view. A larger payload would be built and handed to the NIC,
 * which drops it.
 *
 * \param mtu the interface's MTU (`NetworkInterface::mtu()`), the IP packet's ceiling
 * \param frame_size the UMEM frame size, the whole frame's ceiling
 */
[[nodiscard]] constexpr std::size_t payload_limit(std::size_t mtu, std::size_t frame_size) noexcept {
  const std::size_t on_wire = std::min(mtu, frame_size - net::EthernetHeader::size);
  return on_wire - net::IpHeader::size - net::UdpHeader::size - net::FrameHeader::size;
}

}  // namespace commpass::backends::afxdp
