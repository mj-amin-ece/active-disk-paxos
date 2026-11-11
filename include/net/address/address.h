#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string_view>

/*
 * The common value type of the addresses (layer 2, net). N bytes in an array, compared and hashed by those bytes; each
 * concrete address has its own text form (the base has none). `IpAddress` (4), `MacAddress` (6) and `GidAddress` (16)
 * are the three. The headers, the records and the cluster's tables hold them as values (no vtable).
 */

namespace commpass::net {

/**
 * A network address of N bytes, as a value: copied, compared and hashed by its bytes. The concrete addresses
 * derive from it for the storage and the constructors and add their own text form (`to_string`) and constants;
 * the base has no text form of its own.
 * \tparam N the number of bytes
 */
template<std::size_t N>
class Address {
 protected:
  std::array<std::uint8_t, N> m_bytes{};

 public:
  /** The number of bytes. */
  static constexpr std::size_t size = N;

  /** The all-zero address. */
  constexpr Address() = default;

  /** An address copied from N bytes. */
  explicit Address(std::span<const std::uint8_t, N> bytes) { std::ranges::copy(bytes, m_bytes.begin()); }

  /** An address copied from the N bytes at `bytes`, which must be readable. */
  explicit Address(const std::uint8_t *bytes) { std::copy(bytes, bytes + N, m_bytes.begin()); }

  /** The bytes, in network order (the first byte is the first on the wire). */
  [[nodiscard]] const std::array<std::uint8_t, N> &bytes() const noexcept { return m_bytes; }

  bool operator==(const Address &other) const = default;
};

/** The hash of an address's bytes, for `std::hash` of each concrete address. */
template<std::size_t N>
[[nodiscard]] std::size_t hash_bytes(const std::array<std::uint8_t, N> &bytes) noexcept {
  return std::hash<std::string_view>{}(std::string_view(reinterpret_cast<const char *>(bytes.data()), N));
}

}  // namespace commpass::net

/** Addresses hash by their bytes; the concrete addresses' specialisations inherit this one. */
template<std::size_t N>
struct std::hash<commpass::net::Address<N>> {
  /** The hash of the address's bytes. */
  std::size_t operator()(const commpass::net::Address<N> &address) const noexcept {
    return commpass::net::hash_bytes(address.bytes());
  }
};
