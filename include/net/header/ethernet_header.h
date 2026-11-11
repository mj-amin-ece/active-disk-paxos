#pragma once

#include "net/address/mac_address.h"
#include "net/header/base-header.h"
#include "utils/types.h"

#include <cstdint>
#include <netinet/ether.h>
#include <netinet/in.h>

/*
 * The Ethernet header (layer 2, net): `struct ethhdr` (destination, source, EtherType) read and written through the
 * wrapper's accessors. The AF_XDP backend builds and reads one in front of every frame; the UDP backend leaves it to
 * the kernel.
 */

namespace commpass::net {

/**
 * The Ethernet header, 14 bytes: the destination and source MAC addresses and the EtherType of the payload.
 * The example reads one from raw bytes and queries it:
 * \code{.cpp}
 * EthernetHeader &eth = *reinterpret_cast<EthernetHeader *>(data);
 * eth.from(); // MacAddress("00:11:22:33:44:55")
 * eth.to();   // MacAddress("66:77:88:99:aa:bb")
 * \endcode
 */
class EthernetHeader : public Header<struct ethhdr> {
 public:
  EthernetHeader() = default;

  /** A wrapper holding a copy of `header`. */
  explicit EthernetHeader(const struct ethhdr &header) : Header(header) {}

  /** A wrapper holding `header`, moved in. */
  explicit EthernetHeader(struct ethhdr &&header) noexcept : Header(header) {}

  EthernetHeader(const EthernetHeader &other) = default;
  EthernetHeader(EthernetHeader &&other) noexcept = default;
  EthernetHeader &operator=(const EthernetHeader &other) = default;
  EthernetHeader &operator=(EthernetHeader &&other) noexcept = default;
  ~EthernetHeader() = default;

  /** Zero every field. \return this header */
  EthernetHeader &reset();

  /** Set the source MAC address. \return this header */
  EthernetHeader &set_from(const MacAddress &mac);

  /** Set the destination MAC address. \return this header */
  EthernetHeader &set_to(const MacAddress &mac);

  /** Set the EtherType, given in host order (`ETH_P_IP`) and written in network order. \return this header */
  EthernetHeader &set_type(std::uint16_t type);

  /** The source MAC address. */
  [[nodiscard]] MacAddress from() const noexcept { return MacAddress(m_header.h_source); }

  /** The destination MAC address. */
  [[nodiscard]] MacAddress to() const noexcept { return MacAddress(m_header.h_dest); }
};

// The wrapper has the struct's layout: the bytes of a packet can be read as one.
static_assert(utils::is_transparent_v<EthernetHeader, struct ethhdr>);

}  // namespace commpass::net
