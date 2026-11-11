#pragma once

#include "net/address/address.h"

#include <cstdint>
#include <netinet/in.h>

/*
 * The IPv4 address (layer 2, net): four bytes, read from and written as dotted text. It is also read as the 32-bit
 * integer the socket and IP-header APIs want, in network or host byte order. Discovery and the peer list key the
 * cluster by it; the UDP and AF_XDP backends address with it.
 */

namespace commpass::net {

/** An IPv4 address: four bytes, also handled as a 32-bit integer in either byte order. */
class IpAddress : public Address<4> {
 public:
  /** 0.0.0.0. */
  IpAddress();

  /** From four bytes in network order. */
  explicit IpAddress(std::span<const std::uint8_t, size> bytes);

  /** From the four bytes at `bytes`, in network order. */
  explicit IpAddress(const std::uint8_t *bytes);

  /**
   * From dotted text ("192.168.1.1").
   * \throws `ConfigError` (`invalid-address`) when the text is not an IPv4 address.
   */
  explicit IpAddress(const std::string &text);

  /** From the 32-bit integer in network byte order (`in_addr::s_addr` as it is). */
  static IpAddress from_network_u32(std::uint32_t address);

  /** From the 32-bit integer in host byte order (`0xC0A80101` for 192.168.1.1). */
  static IpAddress from_host_u32(std::uint32_t address);

  /** The address as a 32-bit integer in network byte order (what `in_addr::s_addr` holds). */
  [[nodiscard]] std::uint32_t get_network_u32() const noexcept;

  /** The address as a 32-bit integer in host byte order. */
  [[nodiscard]] std::uint32_t get_host_u32() const noexcept;

  /** Whether the address is an IPv4 multicast group (class D, 224.0.0.0/4: the first byte's top four bits are
   * 1110). */
  [[nodiscard]] bool is_multicast() const noexcept;

  /** The dotted text ("192.168.1.1"), through `inet_ntop` into a buffer of this call's (no shared static state). */
  [[nodiscard]] std::string to_string() const noexcept;

  bool operator==(const IpAddress &other) const = default;

  static const IpAddress ANY;        ///< 0.0.0.0: every local address, what a socket binds to by default
  static const IpAddress BROADCAST;  ///< 255.255.255.255: the limited broadcast
};

}  // namespace commpass::net

template<>
struct std::hash<commpass::net::IpAddress> : std::hash<commpass::net::Address<4>> {};
