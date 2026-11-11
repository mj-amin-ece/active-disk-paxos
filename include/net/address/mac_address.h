#pragma once

#include "net/address/address.h"

#include <cstdint>
#include <initializer_list>

/*
 * The Ethernet address (layer 2, net): six bytes, read from and written as colon-separated hex. The Ethernet
 * header carries two, the discovery record one per node, and the AF_XDP backend addresses frames with them.
 */

namespace commpass::net {

/** The bytes of an Ethernet address. */
inline constexpr std::size_t MAC_ADDRESS_BYTES = 6;

/** An Ethernet (MAC) address: six bytes. */
class MacAddress : public Address<MAC_ADDRESS_BYTES> {
 public:
  /** 00:00:00:00:00:00. */
  MacAddress();

  /** The address whose six bytes are a copy of `bytes`, in network order: the first byte is the first on the wire. */
  explicit MacAddress(std::span<const std::uint8_t, size> bytes);

  /**
   * From a brace list of six bytes (`MacAddress({0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF})`).
   * \throws `ConfigError` (`invalid-address`) when the list has not six bytes.
   */
  MacAddress(std::initializer_list<std::uint8_t> bytes);

  /** The address copied from the six bytes at `bytes`, which must be readable. */
  explicit MacAddress(const std::uint8_t *bytes);

  /**
   * From colon-separated hex text ("00:11:22:33:44:55", `ether_aton`'s notation).
   * \throws `ConfigError` (`invalid-address`) when the text is not an Ethernet address.
   */
  explicit MacAddress(const std::string &text);

  /** The colon-separated hex text (`ether_ntoa`'s form). */
  [[nodiscard]] std::string to_string() const noexcept;

  bool operator==(const MacAddress &other) const = default;

  static const MacAddress BROADCAST;  ///< ff:ff:ff:ff:ff:ff: every station on the link
};

}  // namespace commpass::net

template<>
struct std::hash<commpass::net::MacAddress> : std::hash<commpass::net::Address<commpass::net::MAC_ADDRESS_BYTES>> {};
