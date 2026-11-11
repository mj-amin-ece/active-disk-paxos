#pragma once

#include "net/header/base-header.h"
#include "utils/types.h"

#include <cstdint>
#include <linux/types.h>
#include <netinet/in.h>
#include <netinet/udp.h>

/*
 * The UDP header (layer 2, net): `struct udphdr` (the two ports, the length, the checksum) read and written through the
 * wrapper. The AF_XDP backend builds one per frame and leaves the checksum zero ("none" for UDP over IPv4); the UDP
 * backend leaves the header to the kernel.
 */

namespace commpass::net {

/** The UDP header, 8 bytes: source and destination ports, the length (header included), the checksum. */
class UdpHeader : public Header<struct udphdr> {
 public:
  UdpHeader() = default;

  /** A wrapper holding a copy of `header`. */
  explicit UdpHeader(const struct udphdr &header) : Header(header) {}

  /** A wrapper holding `header`, moved in. */
  explicit UdpHeader(struct udphdr &&header) noexcept : Header(header) {}

  UdpHeader(const UdpHeader &other) = default;
  UdpHeader(UdpHeader &&other) noexcept = default;
  UdpHeader &operator=(const UdpHeader &other) = default;
  UdpHeader &operator=(UdpHeader &&other) noexcept = default;
  ~UdpHeader() = default;

  /** Zero every field. \return this header */
  UdpHeader &reset();

  /** Set the source port, given in host order and written in network order. \return this header */
  UdpHeader &set_source_port(std::uint16_t port);

  /** Set the destination port, given in host order and written in network order. \return this header */
  UdpHeader &set_dest_port(std::uint16_t port);

  /** Set the length of header and payload, given in host order and written in network order. \return this header */
  UdpHeader &set_len(std::uint16_t length);

  /** The source port, in host order. */
  [[nodiscard]] std::uint16_t source_port() const noexcept { return ntohs(m_header.source); }

  /** The destination port, in host order. */
  [[nodiscard]] std::uint16_t dest_port() const noexcept { return ntohs(m_header.dest); }

  /** The length of header and payload, in host order. */
  [[nodiscard]] std::uint16_t len() const noexcept { return ntohs(m_header.len); }

  /** The checksum, in host order (0: none). */
  [[nodiscard]] std::uint16_t csum() const noexcept { return ntohs(m_header.check); }
};

// The wrapper has the struct's layout: the bytes of a packet can be read as one.
static_assert(utils::is_transparent_v<UdpHeader, struct udphdr>);

}  // namespace commpass::net
